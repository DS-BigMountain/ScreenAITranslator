#include "TextDetection.h"
#include "Capture.h"
#include "common/Platform.h"
#include "common/Diagnostics.h"
#include "common/TextMetrics.h"
#include "BundledOcr.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <thread>

namespace sat {
namespace {
RECT TightGlyphBounds(RECT rect, const Image& image) {
    // DB expands a shrunken mask for recognition. Recover glyph height on flat or smoothly varying
    // backgrounds before grouping; expanded recognition crops must not be mistaken for line spacing.
    if (!Valid(rect) || image.bgra.size() != size_t(image.width) * image.height * 4)
        return rect;
    const bool verticalColumn = Height(rect) * 5 > Width(rect) * 6;
    if (verticalColumn) {
        const TextHaloInfo halo = AnalyzeLineHalo(image, rect);
        if (halo.kind != TextHaloKind::None)
            return rect;
    }
    auto key = [](const unsigned char* p) {
        return (int(p[0] >> 4) << 8) | (int(p[1] >> 4) << 4) | (p[2] >> 4);
    };
    const int boxW = Width(rect);
    const int chunkW = boxW > 128 ? 96 : boxW;
    const int chunks = std::max(1, (boxW + chunkW - 1) / chunkW);
    struct ChunkBg {
        int b{}, g{}, r{};
    };
    std::vector<ChunkBg> chunkBg(static_cast<size_t>(chunks));
    std::array<size_t, 4096> colors{};
    bool reliableBg = true;
    for (int c = 0; c < chunks; ++c) {
        const int x0 = rect.left + c * chunkW;
        const int x1 = std::min<int>(rect.right, x0 + chunkW);
        colors.fill(0);
        size_t count = 0;
        for (int y = rect.top; y < rect.bottom; ++y)
            for (int x = x0; x < x1; ++x) {
                ++colors[key(&image.bgra[(size_t(y) * image.width + x) * 4])];
                ++count;
            }
        if (!count)
            return rect;
        auto mode = std::max_element(colors.begin(), colors.end());
        int index = int(mode - colors.begin());
        int b = ((index >> 8) & 15) * 16 + 8;
        int g = ((index >> 4) & 15) * 16 + 8;
        int r = (index & 15) * 16 + 8;
        if (*mode < count * .60)
            reliableBg = false;
        if (*mode < count * .45) {
            std::array<size_t, 4096> ring{};
            size_t ringCount = 0;
            const int rx0 = std::max(0, x0 - 2), rx1 = std::min(image.width, x1 + 2);
            const int ry0 = std::max(0, int(rect.top) - 2), ry1 = std::min(image.height, int(rect.bottom) + 2);
            for (int y = ry0; y < ry1; ++y)
                for (int x = rx0; x < rx1; ++x) {
                    if (x >= x0 && x < x1 && y >= rect.top && y < rect.bottom) {
                        x = x1 - 1;
                        continue;
                    }
                    ++ring[key(&image.bgra[(size_t(y) * image.width + x) * 4])];
                    ++ringCount;
                }
            if (ringCount >= 8) {
                auto ringMode = std::max_element(ring.begin(), ring.end());
                if (*ringMode >= ringCount * .45) {
                    index = int(ringMode - ring.begin());
                    b = ((index >> 8) & 15) * 16 + 8;
                    g = ((index >> 4) & 15) * 16 + 8;
                    r = (index & 15) * 16 + 8;
                }
            }
        }
        chunkBg[size_t(c)] = {b, g, r};
    }
    RECT ink{rect.right, rect.bottom, rect.left, rect.top};
    const int cornerInset = boxW >= 28 ? std::min(5, boxW / 7) : 0;
    for (int y = rect.top; y < rect.bottom; ++y) {
        int pixels = 0, centerPixels = 0, l = rect.right, rr = rect.left;
        int currentRun = 0, maxRun = 0;
        for (int x = rect.left; x < rect.right; ++x) {
            const auto& bg = chunkBg[size_t((x - rect.left) / chunkW)];
            auto p = &image.bgra[(size_t(y) * image.width + x) * 4];
            if (std::abs(int(p[0]) - bg.b) + std::abs(int(p[1]) - bg.g) + std::abs(int(p[2]) - bg.r) > 78) {
                ++pixels;
                if (x >= rect.left + cornerInset && x < rect.right - cornerInset)
                    ++centerPixels;
                ++currentRun;
                maxRun = std::max(maxRun, currentRun);
                l = std::min(l, x);
                rr = std::max(rr, x + 1);
            } else {
                currentRun = 0;
            }
        }
        // Exclude solid horizontal rules, underlines and pill-corner shoulder pixels from glyph bounds.
        const bool isRule = !verticalColumn && boxW >= 32 && maxRun > std::max(24, int(boxW * .55));
        const bool cornerOnlyNoise = cornerInset > 0 && centerPixels == 0 && pixels <= 6;
        const int minRowPixels = (verticalColumn && centerPixels >= 1) ? 1 : std::max(2, boxW / 500);
        if (!isRule && !cornerOnlyNoise && pixels >= minRowPixels && pixels < boxW * .88) {
            ink.left = std::min<LONG>(ink.left, l);
            ink.right = std::max<LONG>(ink.right, rr);
            ink.top = std::min<LONG>(ink.top, y);
            ink.bottom = y + 1;
        }
    }
    if (!Valid(ink) || Height(ink) < 3)
        return rect;
    // Trim pure-background unclip air on the left/right edges while keeping every subtle glyph column.
    // Also skip a faint capsule border rim at the outer box edge when separated from real ink by a
    // clean background moat (>= 3 pure-background columns).
    auto isPureBgCol = [&](int sx) {
        const auto& bg = chunkBg[size_t((sx - rect.left) / chunkW)];
        for (int y = ink.top; y < ink.bottom; ++y) {
            const auto* p = &image.bgra[(size_t(y) * image.width + sx) * 4];
            if (std::abs(int(p[0]) - bg.b) + std::abs(int(p[1]) - bg.g) + std::abs(int(p[2]) - bg.r) > 34)
                return false;
        }
        return true;
    };
    LONG cleanLeft = rect.left, cleanRight = rect.right;
    while (cleanLeft < ink.left - 2 && isPureBgCol(int(cleanLeft)))
        ++cleanLeft;
    if (ink.left - cleanLeft >= 5) {
        int moatRun = 0, moatLeft = -1;
        for (int sx = int(ink.left) - 1; sx >= int(cleanLeft); --sx) {
            if (isPureBgCol(sx)) {
                ++moatRun;
                moatLeft = sx;
            } else if (moatRun >= 3) {
                if (sx - int(cleanLeft) + 1 <= 5)
                    cleanLeft = std::min<LONG>(ink.left - 2, moatLeft + moatRun - 2);
                break;
            } else {
                moatRun = 0;
            }
        }
    }
    while (cleanRight > ink.right + 2 && isPureBgCol(int(cleanRight) - 1))
        --cleanRight;
    if (cleanRight - ink.right >= 5) {
        int moatRun = 0, moatRight = -1;
        for (int sx = int(ink.right); sx < int(cleanRight); ++sx) {
            if (isPureBgCol(sx)) {
                ++moatRun;
                moatRight = sx;
            } else if (moatRun >= 3) {
                if (int(cleanRight) - sx <= 5)
                    cleanRight = std::max<LONG>(ink.right + 2, moatRight - moatRun + 3);
                break;
            } else {
                moatRun = 0;
            }
        }
    }
    ink.left = cleanLeft;
    ink.right = cleanRight;
    // A dense heading fills most of its box with glyph pixels, and the single mode then marks the
    // heading colour as the backdrop, which inverts the measurement. Only a tightening that keeps a
    // plausible ink share counts; however, on a clean uniform-backdrop table cell (reliableBg), small
    // 7-10 px text inside a 28-32 px over-expanded DB box legitimately occupies 20-30% of box height.
    const float heightShare = float(Height(ink)) / float(Height(rect));
    const float minShare =
        (reliableBg && Height(ink) >= 6 && ink.top > rect.top && ink.bottom < rect.bottom) ? .18f : .30f;
    if (heightShare > .92f || heightShare < minShare) {
        ink.top = rect.top;
        ink.bottom = rect.bottom;
    }
    return ink;
}
// A decorated line opens a passage of its own. Bullets, note markers and banner glyphs separate
// sections in UI copy and article pages, and merging across them flattens the page structure into a
// single block that no translation can lay out faithfully. Only full-width decorations qualify:
// ASCII markers also appear inside ordinary sentences, where they start no passage.
bool StartsPassage(const std::string& text) {
    const auto wide = Wide(text);
    const auto first = wide.find_first_not_of(L" \t");
    if (first == std::wstring::npos)
        return false;
    return std::wstring_view(L"◆◇●○◎■□▲△※").find(wide[first]) != std::wstring_view::npos;
}
bool StartsListMarker(const std::string& text) {
    const auto wide = Wide(text);
    const auto first = wide.find_first_not_of(L" \t");
    if (first == std::wstring::npos)
        return false;
    const wchar_t ch = wide[first];
    if (std::wstring_view(L"・•‣◦▪▫◆◇●○◎■□▲△※").find(ch) != std::wstring_view::npos)
        return true;
    if (ch >= 0x2460 && ch <= 0x2473)
        return true;
    if ((ch >= L'0' && ch <= L'9') || (ch >= L'０' && ch <= L'９'))
        return true;
    if ((ch == L'(' || ch == L'（') && first + 1 < wide.size() &&
        ((wide[first + 1] >= L'0' && wide[first + 1] <= L'9') ||
         (wide[first + 1] >= L'０' && wide[first + 1] <= L'９')))
        return true;
    return false;
}
bool HasSeparator(const Image& image, RECT a, RECT b) {
    const int left = std::max(a.left, b.left), right = std::min(a.right, b.right);
    const int span = right - left;
    if (span < 20 || b.top <= a.bottom)
        return false;
    const LONG startY = std::max<LONG>(1, a.bottom);
    const LONG endY = std::min<LONG>(image.height, b.top);
    for (LONG y = startY; y < endY; ++y) {
        int edges = 0;
        int currentRun = 0, maxRun = 0, gap = 0;
        for (int x = left; x < right; ++x) {
            const auto p = (size_t(y) * image.width + x) * 4;
            int delta = 0;
            for (int c = 0; c < 3; ++c)
                delta += std::abs(int(image.bgra[p + c]) - int(image.bgra[p - image.width * 4 + c]));
            if (delta > 28) {
                ++edges;
                currentRun += 1 + gap;
                gap = 0;
                maxRun = std::max(maxRun, currentRun);
            } else if (currentRun > 0 && gap < 1) {
                ++gap;
            } else {
                currentRun = 0;
                gap = 0;
            }
        }
        if ((edges > .60 * span && maxRun >= std::max(16, int(span * .40))) || edges > .75 * span)
            return true;
    }
    return false;
}
bool HasVerticalSeparator(const Image& image, RECT leftRect, RECT rightRect, LONG scanStartX = -1,
                          LONG scanEndX = -1, bool requireExtension = false,
                          bool ignoreFilledStep = false) {
    const LONG top = std::max<LONG>(0, std::max(leftRect.top, rightRect.top));
    const LONG bottom = std::min<LONG>(image.height, std::min(leftRect.bottom, rightRect.bottom));
    const int span = int(bottom - top);
    if (span < 8)
        return false;
    const bool fromInkSpan = scanStartX >= 0 && scanEndX >= 0;
    const LONG rawStart = fromInkSpan ? scanStartX : leftRect.right;
    const LONG rawEnd = fromInkSpan ? scanEndX : rightRect.left;
    // Stay clear of glyph edges and 1 px anti-aliased halos when scanning between tight ink spans
    // so neighbor delta checks (x - 1, x + 1) only inspect true inter-word background or UI dividers.
    const LONG inset = fromInkSpan ? 2 : 1;
    if (rawEnd - rawStart < inset * 2 + 1)
        return false;
    const LONG startX = std::max<LONG>(1, rawStart + inset);
    const LONG endX = std::min<LONG>(image.width - 2, rawEnd - inset - 1);
    if (endX < startX)
        return false;
    auto edgeAt = [&](LONG x, LONG y, int thresh = 16) {
        const auto p = (size_t(y) * image.width + x) * 4;
        int deltaL = 0, deltaR = 0;
        for (int c = 0; c < 3; ++c) {
            deltaL += std::abs(int(image.bgra[p + c]) - int(image.bgra[p - 4 + c]));
            deltaR += std::abs(int(image.bgra[p + c]) - int(image.bgra[p + 4 + c]));
        }
        return std::max(deltaL, deltaR) > thresh;
    };
    auto isThinStrokeAt = [&](LONG x, LONG y) {
        if (x < 2 || x + 2 >= image.width)
            return false;
        const auto p = (size_t(y) * image.width + x) * 4;
        const auto pl = (size_t(y) * image.width + (x - 2)) * 4;
        const auto pr = (size_t(y) * image.width + (x + 2)) * 4;
        int dl = 0, dr = 0;
        for (int c = 0; c < 3; ++c) {
            dl += std::abs(int(image.bgra[p + c]) - int(image.bgra[pl + c]));
            dr += std::abs(int(image.bgra[p + c]) - int(image.bgra[pr + c]));
        }
        return std::min(dl, dr) > 18;
    };
    for (LONG x = startX; x <= endX; ++x) {
        int edges = 0;
        int strongEdges = 0;
        int twoSided = 0;
        int minR = 255, maxR = 0, minG = 255, maxG = 0, minB = 255, maxB = 0;
        int rSum = 0, gSum = 0, bSum = 0;
        for (LONG y = top; y < bottom; ++y) {
            const auto p = (size_t(y) * image.width + x) * 4;
            if (edgeAt(x, y))
                ++edges;
            if (edgeAt(x, y, 48))
                ++strongEdges;
            if (isThinStrokeAt(x, y))
                ++twoSided;
            minR = std::min(minR, int(image.bgra[p + 2]));
            maxR = std::max(maxR, int(image.bgra[p + 2]));
            minG = std::min(minG, int(image.bgra[p + 1]));
            maxG = std::max(maxG, int(image.bgra[p + 1]));
            minB = std::min(minB, int(image.bgra[p + 0]));
            maxB = std::max(maxB, int(image.bgra[p + 0]));
            rSum += int(image.bgra[p + 2]);
            gSum += int(image.bgra[p + 1]);
            bSum += int(image.bgra[p + 0]);
        }
        const int colMeanR = rSum / span, colMeanG = gSum / span, colMeanB = bSum / span;
        auto extColorMatches = [&](LONG y) {
            const auto p = (size_t(y) * image.width + x) * 4;
            return std::abs(int(image.bgra[p + 2]) - colMeanR) +
                       std::abs(int(image.bgra[p + 1]) - colMeanG) +
                       std::abs(int(image.bgra[p + 0]) - colMeanB) <=
                   54;
        };
        const LONG unionTop = std::max<LONG>(0, std::min(leftRect.top, rightRect.top));
        const LONG unionBottom = std::min<LONG>(image.height, std::max(leftRect.bottom, rightRect.bottom));
        const LONG extReach = ignoreFilledStep ? 16 : 8;
        int extTop = 0, extBottom = 0;
        for (LONG y = std::max<LONG>(0, unionTop - extReach); y < unionTop; ++y)
            extTop += (edgeAt(x, y) && extColorMatches(y)) ? 1 : 0;
        for (LONG y = unionBottom; y < std::min<LONG>(image.height, unionBottom + extReach); ++y)
            extBottom += (edgeAt(x, y) && extColorMatches(y)) ? 1 : 0;
        // Require either a deep vertical continuation beyond the union line band (real divider
        // spanning past pill padding), a two-sided drawn stroke, or a strong step edge (> 48).
        // Within 2 px of either box edge, drop shadows of full-height CJK brackets ('『', '」')
        // mimic thin strokes unless they extend well past the text line.
        const bool nearBoxEdge = (x <= startX + 1) || (x >= endX - 1);
        const bool mustExtend = requireExtension || nearBoxEdge;
        const int minExt = ignoreFilledStep ? 13 : 5;
        const bool continuesFar = extTop >= minExt || extBottom >= minExt;
        const bool uniformColor = (maxR - minR) + (maxG - minG) + (maxB - minB) <= 36;
        const bool drawnStroke =
            uniformColor && twoSided > span * .45 && edges > span * .55 &&
            (!mustExtend || continuesFar);
        const bool strongDivider =
            !ignoreFilledStep &&
            ((strongEdges > span * .55 &&
              (mustExtend ? continuesFar : (extTop >= 2 || extBottom >= 2 || span >= 32))) ||
             (edges > span * .72 && continuesFar));
        if (drawnStroke || strongDivider)
            return true;
    }
    // Rounded pill/button borders curve across several columns instead of staying on one vertical x,
    // and continue vertically past the text band (unlike JPEG ringing halos next to glyph stems).
    const LONG cStartX = startX + 1, cEndX = endX - 1;
    if (!requireExtension && cEndX >= cStartX) {
        auto rowMaxGrad = [&](LONG y, int& outX) {
            int bestX = -1, bestGrad = 0;
            for (LONG x = cStartX; x <= cEndX; ++x) {
                const auto p = (size_t(y) * image.width + x) * 4;
                int dL = 0, dR = 0;
                for (int c = 0; c < 3; ++c) {
                    dL += std::abs(int(image.bgra[p + c]) - int(image.bgra[p - 4 + c]));
                    dR += std::abs(int(image.bgra[p + c]) - int(image.bgra[p + 4 + c]));
                }
                const int g = std::max(dL, dR);
                if (g > bestGrad) {
                    bestGrad = g;
                    bestX = int(x);
                }
            }
            outX = bestX;
            return bestGrad;
        };
        int prevEdgeX = -1, curvedHits = 0, curvedContinuous = 0;
        for (LONG y = top; y < bottom; ++y) {
            int bestX = -1;
            const int bestGrad = rowMaxGrad(y, bestX);
            if (bestGrad >= 48 && bestX >= 0) {
                ++curvedHits;
                if (prevEdgeX < 0 || std::abs(bestX - prevEdgeX) <= 2)
                    ++curvedContinuous;
                prevEdgeX = bestX;
            } else {
                prevEdgeX = -1;
            }
        }
        int extHits = 0;
        for (LONG y = std::max<LONG>(0, top - 4); y < top; ++y) {
            int dummy = -1;
            if (rowMaxGrad(y, dummy) >= 42)
                ++extHits;
        }
        for (LONG y = bottom; y < std::min<LONG>(image.height, bottom + 4); ++y) {
            int dummy = -1;
            if (rowMaxGrad(y, dummy) >= 42)
                ++extHits;
        }
        if (extHits >= 2 && curvedHits * 10 >= span * 7 && curvedContinuous * 10 >= span * 6)
            return true;
    }
    return false;
}
struct LineAppearance {
    bool hasInk{};
    bool varyingBg{};
    int bgR{}, bgG{}, bgB{};
    int inkR{}, inkG{}, inkB{};
};
LineAppearance MeasureLineAppearance(const Image& image, RECT rect) {
    LineAppearance result;
    if (!Valid(rect))
        return result;
    const int stepX = std::max(1, Width(rect) / 160);
    std::array<size_t, 4096> bins{};
    size_t sampled = 0;
    auto binOf = [](const unsigned char* p) {
        return (int(p[2] >> 4) << 8) | (int(p[1] >> 4) << 4) | (p[0] >> 4);
    };
    for (int y = rect.top; y < rect.bottom; ++y)
        for (int x = rect.left; x < rect.right; x += stepX) {
            ++bins[binOf(&image.bgra[(size_t(y) * image.width + x) * 4])];
            ++sampled;
        }
    if (!sampled)
        return result;
    int mode = int(std::max_element(bins.begin(), bins.end()) - bins.begin());
    int br = ((mode >> 8) & 15) * 16 + 8, bg = ((mode >> 4) & 15) * 16 + 8,
        bb = (mode & 15) * 16 + 8;
    if (bins[mode] < sampled * .50) {
        std::array<size_t, 4096> ringBins = bins;
        std::vector<int> ringR, ringG, ringB;
        const LONG rLeft = std::max<LONG>(0, rect.left - 2);
        const LONG rTop = std::max<LONG>(0, rect.top - 2);
        const LONG rRight = std::min<LONG>(image.width, rect.right + 2);
        const LONG rBottom = std::min<LONG>(image.height, rect.bottom + 2);
        for (LONG y = rTop; y < rBottom; ++y)
            for (LONG x = rLeft; x < rRight; x += stepX) {
                if (x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom)
                    continue;
                const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                ringBins[binOf(p)] += 2;
                if (y < rect.top || y >= rect.bottom) {
                    ringR.push_back(p[2]);
                    ringG.push_back(p[1]);
                    ringB.push_back(p[0]);
                }
            }
        mode = int(std::max_element(ringBins.begin(), ringBins.end()) - ringBins.begin());
        br = ((mode >> 8) & 15) * 16 + 8;
        bg = ((mode >> 4) & 15) * 16 + 8;
        bb = (mode & 15) * 16 + 8;
        // On a steep horizontal gradient, white glyphs pile into one histogram bin while the
        // exterior backdrop spreads across many bins. Rescue the backdrop with the top/bottom
        // exterior strip median whenever the histogram mode deviates sharply from it.
        if (ringR.size() >= 8) {
            const size_t mid = ringR.size() / 2;
            std::nth_element(ringR.begin(), ringR.begin() + mid, ringR.end());
            std::nth_element(ringG.begin(), ringG.begin() + mid, ringG.end());
            std::nth_element(ringB.begin(), ringB.begin() + mid, ringB.end());
            const int mr = ringR[mid], mg = ringG[mid], mb = ringB[mid];
            if (std::abs(br - mr) + std::abs(bg - mg) + std::abs(bb - mb) > 72) {
                br = mr;
                bg = mg;
                bb = mb;
            }
        }
    }
    long long bgSum[3]{};
    size_t bgCount = 0;
    struct MainInkPx {
        int dist{};
        int r{}, g{}, b{};
    };
    std::vector<MainInkPx> mainInk;
    mainInk.reserve(sampled / 2);
    for (int y = rect.top; y < rect.bottom; ++y)
        for (int x = rect.left; x < rect.right; x += stepX) {
            const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
            const int dist = std::abs(int(p[2]) - br) + std::abs(int(p[1]) - bg) + std::abs(int(p[0]) - bb);
            if (dist < 42) {
                bgSum[0] += p[2];
                bgSum[1] += p[1];
                bgSum[2] += p[0];
                ++bgCount;
            } else if (dist >= 54) {
                mainInk.push_back({dist, p[2], p[1], p[0]});
            }
        }
    if (bgCount >= sampled * .30 && mainInk.size() >= 4 && mainInk.size() <= sampled * .85) {
        // Use the upper quartile of distance-from-backdrop ink pixels (pure glyph core strokes)
        // so anti-aliased fringe and opposite-polarity drop shadows never muddy vivid text hues.
        const size_t cut = mainInk.size() >= 16 ? (mainInk.size() * 3) / 4 : mainInk.size() / 2;
        std::nth_element(mainInk.begin(), mainInk.begin() + cut, mainInk.end(),
                         [](const MainInkPx& a, const MainInkPx& b) { return a.dist < b.dist; });
        long long cSum[3]{};
        size_t cCnt = 0;
        for (size_t k = cut; k < mainInk.size(); ++k) {
            cSum[0] += mainInk[k].r;
            cSum[1] += mainInk[k].g;
            cSum[2] += mainInk[k].b;
            ++cCnt;
        }
        if (cCnt >= 2) {
            result.hasInk = true;
            result.bgR = int(bgSum[0] / bgCount);
            result.bgG = int(bgSum[1] / bgCount);
            result.bgB = int(bgSum[2] / bgCount);
            result.inkR = int(cSum[0] / cCnt);
            result.inkG = int(cSum[1] / cCnt);
            result.inkB = int(cSum[2] / cCnt);
            return result;
        }
    }
    // Photo/bokeh/gradient fallback: measure local top/bottom exterior backdrop per 48 px tile so
    // distinct glyph colors (e.g. white bold title vs gold subtitle on bokeh, or red warning vs
    // white body over semi-transparent artwork) are still measured accurately and never merge.
    constexpr int kTileW = 48;
    const int bw = Width(rect);
    const int nTiles = std::max(1, (bw + kTileW - 1) / kTileW);
    const LONG ryTop0 = std::max<LONG>(0, rect.top - 3);
    const LONG ryBot1 = std::min<LONG>(image.height, rect.bottom + 3);
    long long tBgSum[3]{};
    size_t tBgCnt = 0;
    struct InkPx {
        int dist{};
        int r{}, g{}, b{};
    };
    std::vector<InkPx> inkPixels;
    inkPixels.reserve(sampled / 2);
    for (int t = 0; t < nTiles; ++t) {
        const LONG tx0 = rect.left + t * kTileW;
        const LONG tx1 = std::min<LONG>(rect.right, tx0 + kTileW);
        std::vector<int> er, eg, eb;
        for (LONG y = ryTop0; y < rect.top; ++y)
            for (LONG x = tx0; x < tx1; x += stepX) {
                const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                er.push_back(p[2]);
                eg.push_back(p[1]);
                eb.push_back(p[0]);
            }
        for (LONG y = rect.bottom; y < ryBot1; ++y)
            for (LONG x = tx0; x < tx1; x += stepX) {
                const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                er.push_back(p[2]);
                eg.push_back(p[1]);
                eb.push_back(p[0]);
            }
        if (er.size() < 4)
            continue;
        const size_t mid = er.size() / 2;
        std::nth_element(er.begin(), er.begin() + mid, er.end());
        std::nth_element(eg.begin(), eg.begin() + mid, eg.end());
        std::nth_element(eb.begin(), eb.begin() + mid, eb.end());
        const int lr = er[mid], lg = eg[mid], lb = eb[mid];
        tBgSum[0] += lr;
        tBgSum[1] += lg;
        tBgSum[2] += lb;
        ++tBgCnt;
        for (LONG y = rect.top; y < rect.bottom; ++y)
            for (LONG x = tx0; x < tx1; x += stepX) {
                const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                const int d = std::abs(int(p[2]) - lr) + std::abs(int(p[1]) - lg) + std::abs(int(p[0]) - lb);
                if (d >= 60)
                    inkPixels.push_back({d, p[2], p[1], p[0]});
            }
    }
    if (tBgCnt == 0 || inkPixels.size() < 8)
        return result;
    // Use the upper quartile of distance-from-backdrop ink pixels (pure core stroke centers,
    // excluding anti-aliased fringe and dark drop shadows) so vivid text keeps its true hue.
    const size_t cut = inkPixels.size() >= 16 ? (inkPixels.size() * 3) / 4 : inkPixels.size() / 2;
    std::nth_element(inkPixels.begin(), inkPixels.begin() + cut, inkPixels.end(),
                     [](const InkPx& a, const InkPx& b) { return a.dist < b.dist; });
    long long cSum[3]{};
    size_t cCnt = 0;
    for (size_t k = cut; k < inkPixels.size(); ++k) {
        cSum[0] += inkPixels[k].r;
        cSum[1] += inkPixels[k].g;
        cSum[2] += inkPixels[k].b;
        ++cCnt;
    }
    if (cCnt < 4)
        return result;
    result.hasInk = true;
    result.varyingBg = true;
    result.bgR = int(tBgSum[0] / tBgCnt);
    result.bgG = int(tBgSum[1] / tBgCnt);
    result.bgB = int(tBgSum[2] / tBgCnt);
    result.inkR = int(cSum[0] / cCnt);
    result.inkG = int(cSum[1] / cCnt);
    result.inkB = int(cSum[2] / cCnt);
    return result;
}
bool AppearanceMatches(const LineAppearance& a, const LineAppearance& b) {
    if (!a.hasInk || !b.hasInk)
        return true;
    const int bgDiff = std::abs(a.bgR - b.bgR) + std::abs(a.bgG - b.bgG) + std::abs(a.bgB - b.bgB);
    const int maxBgDiff = (a.varyingBg || b.varyingBg) ? 68 : 32;
    if (bgDiff > maxBgDiff)
        return false;
    const int inkDiff = std::abs(a.inkR - b.inkR) + std::abs(a.inkG - b.inkG) + std::abs(a.inkB - b.inkB);
    const auto chromaOf = [](int r, int g, int b) {
        return std::max({r, g, b}) - std::min({r, g, b});
    };
    const int chromaA = chromaOf(a.inkR, a.inkG, a.inkB);
    const int chromaB = chromaOf(b.inkR, b.inkG, b.inkB);
    // Keep vivid/colored lines (e.g. gold subtitle, red warning, cyan heading) strictly separate
    // from neutral white/black text even when anti-aliasing softens RGB differences.
    if (std::abs(chromaA - chromaB) >= 52 && inkDiff >= 52)
        return false;
    if (inkDiff <= 68)
        return true;
    // On identical flat backgrounds, anti-aliasing density differences between dense CJK/bold lines
    // and thin Latin/inline-colored runs shift mean RGB modestly while preserving low chroma and
    // matching dark/light luminance polarity. Keep muted captions and strong color shifts distinct.
    if (!a.varyingBg && !b.varyingBg && bgDiff <= 16 && inkDiff <= 96) {
        const auto lumOf = [](int r, int g, int b) { return (r * 3 + g * 6 + b) / 10; };
        const int bgLumA = lumOf(a.bgR, a.bgG, a.bgB), bgLumB = lumOf(b.bgR, b.bgG, b.bgB);
        const int inkLumA = lumOf(a.inkR, a.inkG, a.inkB), inkLumB = lumOf(b.inkR, b.inkG, b.inkB);
        const int polA = bgLumA - inkLumA, polB = bgLumB - inkLumB;
        const bool samePol = (polA >= 50 && polB >= 50) || (polA <= -50 && polB <= -50);
        if (samePol && std::abs(inkLumA - inkLumB) <= 28 &&
            chromaA <= 44 && chromaB <= 44)
            return true;
    }
    return false;
}
std::pair<LONG, LONG> HorizontalInkSpan(const Image& image, RECT rect, const LineAppearance& app) {
    if (!Valid(rect) || !app.hasInk)
        return {rect.left, rect.right};
    LONG minX = rect.right, maxX = rect.left;
    for (LONG y = rect.top; y < rect.bottom; ++y) {
        const auto* row = &image.bgra[size_t(y) * image.width * 4];
        for (LONG x = rect.left; x < rect.right; ++x) {
            const auto* p = &row[size_t(x) * 4];
            const int dist =
                std::abs(int(p[2]) - app.bgR) + std::abs(int(p[1]) - app.bgG) + std::abs(int(p[0]) - app.bgB);
            if (dist >= 48) {
                minX = std::min(minX, x);
                maxX = std::max(maxX, x + 1);
            }
        }
    }
    if (minX >= maxX)
        return {rect.left, rect.right};
    return {minX, maxX};
}
LONG MaxBlankSpanInGap(const Image& image, LONG startX, LONG endX, LONG top, LONG bottom,
                       const LineAppearance& a, const LineAppearance& b) {
    if (endX <= startX)
        return 0;
    const LONG x0 = std::max<LONG>(0, startX);
    const LONG x1 = std::min<LONG>(image.width, endX);
    const LONG y0 = std::max<LONG>(0, top);
    const LONG y1 = std::min<LONG>(image.height, bottom);
    if (x1 <= x0 || y1 <= y0)
        return endX - startX;
    LONG maxRun = 0, curRun = 0;
    for (LONG x = x0; x < x1; ++x) {
        bool hasInk = false;
        for (LONG y = y0; y < y1; ++y) {
            const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
            const int da = a.hasInk ? (std::abs(int(p[2]) - a.bgR) + std::abs(int(p[1]) - a.bgG) +
                                       std::abs(int(p[0]) - a.bgB))
                                    : 999;
            const int db = b.hasInk ? (std::abs(int(p[2]) - b.bgR) + std::abs(int(p[1]) - b.bgG) +
                                       std::abs(int(p[0]) - b.bgB))
                                    : 999;
            if (std::min(da, db) >= 38) {
                hasInk = true;
                break;
            }
        }
        if (hasInk) {
            curRun = 0;
        } else {
            ++curRun;
            maxRun = std::max(maxRun, curRun);
        }
    }
    return maxRun;
}
bool SharesGradientAcrossGap(const Image& image, RECT leftRect, RECT rightRect, const LineAppearance& lApp,
                             const LineAppearance& rApp) {
    const LONG seamX0 = std::max<LONG>(0, leftRect.right - 6);
    const LONG seamX1 = std::min<LONG>(image.width - 1, rightRect.left + 6);
    if (seamX1 - seamX0 < 4 || seamX1 - seamX0 > 120)
        return false;
    // Check a clean 3 px exterior strip just above or below the line band across the seam: on a
    // smooth horizontal gradient, adjacent columns change gradually (<= 16 RGB/px) without a sharp
    // card or button edge.
    const LONG topBand = std::min(leftRect.top, rightRect.top);
    const LONG botBand = std::max(leftRect.bottom, rightRect.bottom);
    auto smoothStrip = [&](LONG sy0, LONG sy1) -> bool {
        sy0 = std::clamp<LONG>(sy0, 0, image.height);
        sy1 = std::clamp<LONG>(sy1, sy0, image.height);
        if (sy1 - sy0 < 2)
            return false;
        int prevR = -1, prevG = -1, prevB = -1;
        int startR = 0, startG = 0, startB = 0;
        int endR = 0, endG = 0, endB = 0;
        int maxAdjStep = 0;
        for (LONG x = seamX0; x <= seamX1; ++x) {
            int sr = 0, sg = 0, sb = 0, cnt = 0;
            for (LONG y = sy0; y < sy1; ++y) {
                const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                sr += p[2];
                sg += p[1];
                sb += p[0];
                ++cnt;
            }
            const int cr = sr / cnt, cg = sg / cnt, cb = sb / cnt;
            if (prevR < 0) {
                startR = cr;
                startG = cg;
                startB = cb;
            } else {
                const int adj = std::abs(cr - prevR) + std::abs(cg - prevG) + std::abs(cb - prevB);
                maxAdjStep = std::max(maxAdjStep, adj);
            }
            prevR = cr;
            prevG = cg;
            prevB = cb;
            endR = cr;
            endG = cg;
            endB = cb;
        }
        const int seamSpanDiff =
            std::abs(endR - startR) + std::abs(endG - startG) + std::abs(endB - startB);
        return maxAdjStep <= 16 && seamSpanDiff <= 48;
    };
    const bool smoothSeam = smoothStrip(topBand - 5, topBand - 2) || smoothStrip(botBand + 2, botBand + 5);
    if (!smoothSeam)
        return false;
    // On wide steep gradients, whole-box appearance mixes gradient stops into ink sums. Measure
    // narrow 48 px edge strips right next to the seam where the backdrop is locally uniform.
    const RECT localL{std::max(leftRect.left, leftRect.right - 48), leftRect.top, leftRect.right, leftRect.bottom};
    const RECT localR{rightRect.left, rightRect.top, std::min(rightRect.right, rightRect.left + 48), rightRect.bottom};
    const LineAppearance locAppL = MeasureLineAppearance(image, localL);
    const LineAppearance locAppR = MeasureLineAppearance(image, localR);
    const auto& useL = locAppL.hasInk ? locAppL : lApp;
    const auto& useR = locAppR.hasInk ? locAppR : rApp;
    if (useL.hasInk && useR.hasInk) {
        const int inkDiff = std::abs(useL.inkR - useR.inkR) + std::abs(useL.inkG - useR.inkG) +
                            std::abs(useL.inkB - useR.inkB);
        if (inkDiff > 78)
            return false;
    }
    return true;
}
bool SharesEnclosedPillAcrossGap(const Image& image, RECT leftRect, RECT rightRect, const LineAppearance& lApp,
                                 const LineAppearance& rApp) {
    if (!lApp.hasInk || !rApp.hasInk)
        return false;
    const int bgDiff = std::abs(lApp.bgR - rApp.bgR) + std::abs(lApp.bgG - rApp.bgG) +
                       std::abs(lApp.bgB - rApp.bgB);
    if (bgDiff > 12)
        return false;
    const LONG x0 = std::max<LONG>(0, leftRect.right);
    const LONG x1 = std::min<LONG>(image.width, rightRect.left);
    const LONG y0 = std::max<LONG>(0, std::max(leftRect.top, rightRect.top));
    const LONG y1 = std::min<LONG>(image.height, std::min(leftRect.bottom, rightRect.bottom));
    if (x1 - x0 < 4 || y1 <= y0)
        return false;
    const LONG aboveY0 = std::max<LONG>(0, std::min(leftRect.top, rightRect.top) - 7);
    const LONG aboveY1 = std::max<LONG>(0, std::min(leftRect.top, rightRect.top) - 3);
    const LONG belowY0 = std::min<LONG>(image.height, std::max(leftRect.bottom, rightRect.bottom) + 3);
    const LONG belowY1 = std::min<LONG>(image.height, std::max(leftRect.bottom, rightRect.bottom) + 7);
    if (aboveY1 <= aboveY0 || belowY1 <= belowY0)
        return false;
    int pillCols = 0, outerDiffCols = 0, total = 0;
    for (LONG x = x0; x < x1; ++x) {
        ++total;
        int matchIn = 0, rowsIn = 0;
        for (LONG y = y0; y < y1; ++y) {
            const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
            if (std::abs(int(p[2]) - lApp.bgR) + std::abs(int(p[1]) - lApp.bgG) +
                    std::abs(int(p[0]) - lApp.bgB) <=
                16)
                ++matchIn;
            ++rowsIn;
        }
        if (rowsIn > 0 && matchIn * 10 >= rowsIn * 6)
            ++pillCols;
        int aboveDiff = 0, aboveCnt = 0, belowDiff = 0, belowCnt = 0;
        for (LONG y = aboveY0; y < aboveY1; ++y) {
            const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
            aboveDiff += std::abs(int(p[2]) - lApp.bgR) + std::abs(int(p[1]) - lApp.bgG) +
                         std::abs(int(p[0]) - lApp.bgB);
            ++aboveCnt;
        }
        for (LONG y = belowY0; y < belowY1; ++y) {
            const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
            belowDiff += std::abs(int(p[2]) - lApp.bgR) + std::abs(int(p[1]) - lApp.bgG) +
                         std::abs(int(p[0]) - lApp.bgB);
            ++belowCnt;
        }
        if (aboveCnt > 0 && belowCnt > 0 && aboveDiff >= aboveCnt * 18 && belowDiff >= belowCnt * 18)
            ++outerDiffCols;
    }
    return total > 0 && pillCols * 10 >= total * 7 && outerDiffCols * 10 >= total * 7;
}
bool IsUnreadText(std::string_view text) {
    return text.find_first_not_of(" \t\r\n") == std::string::npos;
}
bool EndsSentence(std::string_view text) {
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n'))
        text.remove_suffix(1);
    if (text.empty())
        return false;
    const char c = text.back();
    if (c == '.' || c == '!' || c == '?' || c == ':')
        return true;
    constexpr std::string_view kUtf8Closers[] = {"。", "！", "？", "：", "”", "」", "』",
                                                  "؟",  "؛",  "۔",  "।",  "॥"};
    for (auto closer : kUtf8Closers)
        if (text.size() >= closer.size() && text.substr(text.size() - closer.size()) == closer)
            return true;
    return false;
}
OrientedBox TightenOrientedBounds(OrientedBox obb, const Image& image) {
    if (!obb.valid() || image.bgra.size() != size_t(image.width) * image.height * 4)
        return obb;
    constexpr double kPi = 3.14159265358979323846;
    const float rad = float(double(obb.angleDeg) * kPi / 180.0);
    const float cosA = std::cos(rad), sinA = std::sin(rad);
    const float hw = obb.width * .5f, hh = obb.height * .5f;
    const int x0 = std::max(0, int(std::floor(obb.centerX - std::abs(cosA) * hw - std::abs(sinA) * hh)));
    const int x1 = std::min(image.width, int(std::ceil(obb.centerX + std::abs(cosA) * hw + std::abs(sinA) * hh)));
    const int y0 = std::max(0, int(std::floor(obb.centerY - std::abs(sinA) * hw - std::abs(cosA) * hh)));
    const int y1 = std::min(image.height, int(std::ceil(obb.centerY + std::abs(sinA) * hw + std::abs(cosA) * hh)));
    if (x1 <= x0 || y1 <= y0)
        return obb;
    std::array<size_t, 4096> hist{};
    size_t sampled = 0;
    auto key = [](const unsigned char* p) {
        return (int(p[2] >> 4) << 8) | (int(p[1] >> 4) << 4) | int(p[0] >> 4);
    };
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            const float dx = float(x) - obb.centerX, dy = float(y) - obb.centerY;
            const float lu = dx * cosA + dy * sinA;
            const float lv = -dx * sinA + dy * cosA;
            if (std::abs(lu) <= hw && std::abs(lv) <= hh) {
                ++hist[key(&image.bgra[(size_t(y) * image.width + x) * 4])];
                ++sampled;
            }
        }
    if (!sampled)
        return obb;
    const int mode = int(std::max_element(hist.begin(), hist.end()) - hist.begin());
    const int br = ((mode >> 8) & 15) * 16 + 8, bg = ((mode >> 4) & 15) * 16 + 8,
              bb = (mode & 15) * 16 + 8;
    float minU = hw, maxU = -hw, minV = hh, maxV = -hh;
    size_t inkCount = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            const float dx = float(x) - obb.centerX, dy = float(y) - obb.centerY;
            const float lu = dx * cosA + dy * sinA;
            const float lv = -dx * sinA + dy * cosA;
            if (std::abs(lu) > hw || std::abs(lv) > hh)
                continue;
            const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
            if (std::abs(int(p[2]) - br) + std::abs(int(p[1]) - bg) + std::abs(int(p[0]) - bb) >= 72) {
                minU = std::min(minU, lu);
                maxU = std::max(maxU, lu);
                minV = std::min(minV, lv);
                maxV = std::max(maxV, lv);
                ++inkCount;
            }
        }
    if (inkCount < 6 || maxU <= minU || maxV <= minV)
        return obb;
    const float newW = std::clamp(maxU - minU + 4.f, 6.f, obb.width);
    const float newH = std::clamp(maxV - minV + 4.f, 6.f, obb.height);
    if (newH < obb.height * .30f || newW < obb.width * .30f)
        return obb;
    const float midU = .5f * (minU + maxU), midV = .5f * (minV + maxV);
    return {obb.centerX + midU * cosA - midV * sinA, obb.centerY + midU * sinA + midV * cosA, newW, newH,
            obb.angleDeg};
}
RECT BoundingRectOfObb(const OrientedBox& obb, int imgW, int imgH) {
    constexpr double kPi = 3.14159265358979323846;
    const float rad = float(double(obb.angleDeg) * kPi / 180.0);
    const float cosA = std::abs(std::cos(rad)), sinA = std::abs(std::sin(rad));
    const float hw = obb.width * .5f, hh = obb.height * .5f;
    const float rx = cosA * hw + sinA * hh, ry = sinA * hw + cosA * hh;
    return {std::clamp(LONG(std::floor(obb.centerX - rx)), 0L, LONG(std::max(0, imgW - 1))),
            std::clamp(LONG(std::floor(obb.centerY - ry)), 0L, LONG(std::max(0, imgH - 1))),
            std::clamp(LONG(std::ceil(obb.centerX + rx)), 1L, LONG(imgW)),
            std::clamp(LONG(std::ceil(obb.centerY + ry)), 1L, LONG(imgH))};
}
bool HasBubbleBoundaryBetween(const Image& image, RECT leftRect, RECT rightRect, const LineAppearance& app,
                              float stripW) {
    const LONG gapStart = leftRect.right;
    const LONG gapEnd = rightRect.left;
    const LONG spacing = gapEnd - gapStart;
    const LONG minH = std::min(Height(leftRect), Height(rightRect));
    const LONG overlapTop = std::max(leftRect.top, rightRect.top);
    const LONG overlapBot = std::min(leftRect.bottom, rightRect.bottom);
    const LONG overlapSpan = overlapBot - overlapTop;
    if (spacing > LONG(stripW * .45f)) {
        if (overlapSpan < LONG(float(minH) * .55f))
            return true;
        if (std::abs(leftRect.top - rightRect.top) > LONG(stripW * 1.65f) &&
            std::abs(((leftRect.top + leftRect.bottom) - (rightRect.top + rightRect.bottom)) / 2) >
                LONG(stripW * 1.45f))
            return true;
    }
    if (!app.hasInk || image.bgra.size() != size_t(image.width) * image.height * 4)
        return false;
    const LONG x0 = std::clamp<LONG>(gapStart - 1, 0, image.width - 1);
    const LONG x1 = std::clamp<LONG>(gapEnd + 1, x0 + 1, image.width);
    const LONG minTop = std::clamp<LONG>(std::min(leftRect.top, rightRect.top) - 4, 0, image.height - 1);
    const LONG maxBot = std::clamp<LONG>(std::max(leftRect.bottom, rightRect.bottom) + 4, minTop + 1, image.height);
    const LONG maxTop = std::clamp<LONG>(std::max(leftRect.top, rightRect.top), minTop, maxBot);
    const LONG minBot = std::clamp<LONG>(std::min(leftRect.bottom, rightRect.bottom), minTop, maxBot);
    const auto isBg = [&](LONG x, LONG y, int tol = 46) {
        const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
        return std::abs(int(p[2]) - app.bgR) + std::abs(int(p[1]) - app.bgG) + std::abs(int(p[0]) - app.bgB) <
               tol;
    };
    // Check concave corner artwork between staggered bubbles: if exterior pixels enter the union
    // corners outside the shorter bubble, the two regions belong to separate connected bubbles.
    auto cornerNonBgShare = [&](LONG cy0, LONG cy1) -> double {
        if (cy1 - cy0 < 6 || x1 - x0 < 6)
            return 0.0;
        size_t nonBg = 0, total = 0;
        for (LONG y = cy0; y < cy1; ++y)
            for (LONG x = x0 + 2; x < x1 - 2; ++x) {
                if (!isBg(x, y, 42))
                    ++nonBg;
                ++total;
            }
        return total > 0 ? double(nonBg) / double(total) : 0.0;
    };
    const bool flushTopTight =
        spacing <= LONG(stripW * .45f) &&
        std::abs(leftRect.top - rightRect.top) <= std::max<LONG>(6, LONG(stripW * .25f));
    if (cornerNonBgShare(minTop, maxTop) >= 0.24 ||
        (!flushTopTight && cornerNonBgShare(minBot, maxBot) >= 0.24))
        return true;
    // Detect top/bottom bubble wall pinches (even when an open white throat remains in the middle).
    if (x1 - x0 >= 4 && overlapSpan >= 12) {
        const LONG pinchBand = std::max<LONG>(6, overlapSpan / 3);
        int topPinchCols = 0, botPinchCols = 0, spanWallCols = 0;
        for (LONG x = x0 + 1; x < x1 - 1; ++x) {
            int topDark = 0, botDark = 0, midDark = 0;
            for (LONG y = minTop; y < std::min(maxBot, overlapTop + pinchBand); ++y)
                if (!isBg(x, y, 52))
                    ++topDark;
            for (LONG y = std::max(minTop, overlapBot - pinchBand); y < maxBot; ++y)
                if (!isBg(x, y, 52))
                    ++botDark;
            for (LONG y = overlapTop; y < overlapBot; ++y)
                if (!isBg(x, y, 52))
                    ++midDark;
            if (topDark >= 3)
                ++topPinchCols;
            if (botDark >= 3)
                ++botPinchCols;
            if (midDark * 10 >= overlapSpan * 5)
                ++spanWallCols;
        }
        if ((topPinchCols >= 2 && botPinchCols >= 2) || spanWallCols >= 1)
            return true;
    }
    return false;
}
struct CellTextProfile {
    int nonSpace{};
    int digits{};
    int letters{};
    int cjk{};
    int words{};
    int tokenCount{};
    bool hasDashOrCurrency{};
    bool endsSentencePunct{};
    bool endsStrongSentencePunct{};
    bool endsClausePunct{};
    bool hasInteriorSentenceEnd{};
    bool endsColon{};
    bool endsWordHyphen{};
    bool startsLowerAscii{};
};
CellTextProfile AnalyzeCellText(std::string_view text) {
    CellTextProfile profile;
    bool inWord = false;
    bool inToken = false;
    bool seenNonSpace = false;
    int curAsciiWordLen = 0;
    bool sawCjkSentenceEnd = false;
    bool sawAsciiSentenceEnd = false;
    bool sawSpaceAfterAsciiEnd = false;
    char32_t prevNonSpace = 0;
    char32_t lastNonSpace = 0;
    for (size_t idx = 0; idx < text.size();) {
        const char32_t cp = NextCodePoint(text, idx);
        if (cp == U' ' || cp == U'\t' || cp == U'\r' || cp == U'\n' || cp == 0x3000) {
            inWord = false;
            inToken = false;
            curAsciiWordLen = 0;
            if (sawAsciiSentenceEnd)
                sawSpaceAfterAsciiEnd = true;
            continue;
        }
        if (sawCjkSentenceEnd || (sawAsciiSentenceEnd && sawSpaceAfterAsciiEnd))
            profile.hasInteriorSentenceEnd = true;
        sawCjkSentenceEnd = false;
        sawAsciiSentenceEnd = false;
        sawSpaceAfterAsciiEnd = false;
        if (!seenNonSpace) {
            seenNonSpace = true;
            profile.startsLowerAscii = (cp >= U'a' && cp <= U'z');
        }
        if (!inToken) {
            ++profile.tokenCount;
            inToken = true;
        }
        ++profile.nonSpace;
        const bool isAsciiDigit = (cp >= U'0' && cp <= U'9');
        const bool isFullDigit = (cp >= 0xFF10 && cp <= 0xFF19);
        const bool isAsciiLetter = (cp >= U'A' && cp <= U'Z') || (cp >= U'a' && cp <= U'z');
        const bool isExtLetter =
            (cp >= 0x00C0 && cp <= 0x024F) || (cp >= 0x0370 && cp <= 0x052F) ||
            (cp >= 0x0590 && cp <= 0x06FF) || (cp >= 0x0900 && cp <= 0x0E7F) ||
            (cp >= 0x1E00 && cp <= 0x1EFF);
        const bool isCjk =
            (cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
            (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xAC00 && cp <= 0xD7AF) ||
            (cp >= 0xFF65 && cp <= 0xFF9F);
        if (isAsciiDigit || isFullDigit) {
            ++profile.digits;
            inWord = false;
            curAsciiWordLen = 0;
        } else if (isAsciiLetter || isExtLetter) {
            ++profile.letters;
            if (!inWord) {
                ++profile.words;
                inWord = true;
            }
            curAsciiWordLen = isAsciiLetter ? (curAsciiWordLen + 1) : 0;
        } else if (isCjk) {
            ++profile.cjk;
            inWord = false;
            curAsciiWordLen = 0;
        } else {
            inWord = false;
            if (cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F) {
                sawCjkSentenceEnd = true;
            } else if (cp == U'!' || cp == U'?' ||
                       (cp == U'.' && (curAsciiWordLen >= 4 || lastNonSpace == U')' ||
                                       lastNonSpace == U'%' || lastNonSpace == U'"'))) {
                sawAsciiSentenceEnd = true;
            }
            curAsciiWordLen = 0;
            if (cp == U'$' || cp == 0xFF04 || cp == 0x20AC || cp == 0x00A3 || cp == 0x00A5 ||
                cp == 0xFFE5 || cp == U'-' || cp == 0x2013 || cp == 0x2014 || cp == 0x2015 ||
                cp == 0x2212 || cp == 0x2500 || cp == 0xFF0D) {
                profile.hasDashOrCurrency = true;
            }
        }
        prevNonSpace = lastNonSpace;
        lastNonSpace = cp;
    }
    if (lastNonSpace == U'.' || lastNonSpace == U'!' || lastNonSpace == U'?' ||
        lastNonSpace == U',' || lastNonSpace == U';' || lastNonSpace == U':' ||
        lastNonSpace == 0x3002 || lastNonSpace == 0xFF01 || lastNonSpace == 0xFF1F ||
        lastNonSpace == 0xFF0C || lastNonSpace == 0xFF1B || lastNonSpace == 0xFF1A) {
        profile.endsSentencePunct = true;
    }
    if (lastNonSpace == 0x3002 || lastNonSpace == U'!' || lastNonSpace == U'?' ||
        lastNonSpace == 0xFF01 || lastNonSpace == 0xFF1F) {
        profile.endsStrongSentencePunct = true;
    }
    profile.endsClausePunct = (lastNonSpace == U',' || lastNonSpace == U';' ||
                               lastNonSpace == 0xFF0C || lastNonSpace == 0xFF1B ||
                               lastNonSpace == 0x3001);
    profile.endsColon = (lastNonSpace == U':' || lastNonSpace == 0xFF1A);
    profile.endsWordHyphen =
        (lastNonSpace == U'-' || lastNonSpace == 0x2010 || lastNonSpace == 0x00AD) &&
        ((prevNonSpace >= U'A' && prevNonSpace <= U'Z') ||
         (prevNonSpace >= U'a' && prevNonSpace <= U'z'));
    return profile;
}
bool IsNumericTabularCell(const CellTextProfile& profile, RECT rect, float refH) {
    if (profile.nonSpace == 0 || profile.endsStrongSentencePunct)
        return false;
    // Pure dash / currency-dash / null-cell marker (e.g. "—", "-", "$—", "--").
    if (profile.digits == 0 && profile.letters == 0 && profile.cjk == 0)
        return profile.hasDashOrCurrency && profile.nonSpace <= 4 && float(Width(rect)) <= refH * 6.f;
    if (profile.digits == 0)
        return false;
    // Pure numeric / financial / scientific range cell (including horizontally merged multi-column
    // numeric strips like "$177,015 $222,398 $221,474" or "27.6±4.3 (14.5-51.8)" or "< 0.001").
    if (profile.letters == 0 && profile.cjk == 0)
        return true;
    // Short numeric + unit / date / code token (e.g. "12.5 ms", "Q1 2024", "2015年", "p < 0.05"),
    // excluding wide prose lines that merely mention numbers.
    if (float(Width(rect)) > refH * 14.f || profile.cjk > 3)
        return false;
    if (profile.letters <= 3 && profile.cjk <= 2)
        return profile.nonSpace <= 16;
    return profile.digits >= 2 && profile.letters <= 10 && profile.words <= 2 &&
           profile.digits * 2 >= profile.letters + profile.cjk * 2;
}
bool IsShortTabularValue(const CellTextProfile& profile, RECT rect, float refH) {
    if (IsNumericTabularCell(profile, rect, refH))
        return true;
    if (profile.nonSpace == 0 || profile.endsSentencePunct || profile.endsWordHyphen)
        return false;
    if (float(Width(rect)) > refH * 11.f)
        return false;
    return profile.tokenCount == 1 && profile.nonSpace <= 12 && profile.cjk <= 4;
}
bool IsCompactTableCell(const CellTextProfile& profile, RECT rect, float refH) {
    if (IsShortTabularValue(profile, rect, refH))
        return true;
    if (profile.nonSpace == 0 || profile.endsWordHyphen || profile.startsLowerAscii)
        return false;
    if (profile.endsSentencePunct && !profile.endsColon)
        return false;
    if (float(Width(rect)) > refH * 12.f)
        return false;
    return profile.words <= 3 && profile.cjk <= 7 && profile.nonSpace <= 20;
}
} // namespace
struct BubbleCheck {
    bool enclosed{};
    bool strict{};
};
BubbleCheck CheckBubbleEnclosure(const Image& image, RECT rect);

TextHaloInfo AnalyzeLineHalo(const Image& image, RECT rect) {
    TextHaloInfo result;
    if (!Valid(rect) || image.width <= 0 || image.height <= 0 ||
        image.bgra.size() != size_t(image.width) * size_t(image.height) * 4)
        return result;
    RECT clipped{};
    const RECT imgBounds{0, 0, image.width, image.height};
    if (!IntersectRect(&clipped, &rect, &imgBounds) || !Valid(clipped))
        return result;
    const int rw = Width(clipped), rh = Height(clipped);
    if (rw < 6 || rh < 6)
        return result;
    // Cap patch size for pathological giant boxes so analysis stays sub-millisecond.
    const int pad = std::clamp(std::min(rw, rh) / 2, 6, 16);
    const int x0 = std::max(0, int(clipped.left) - pad);
    const int y0 = std::max(0, int(clipped.top) - pad);
    const int x1 = std::min(image.width, int(clipped.right) + pad);
    const int y1 = std::min(image.height, int(clipped.bottom) + pad);
    const int pw = x1 - x0, ph = y1 - y0;
    if (pw <= 0 || ph <= 0 || int64_t(pw) * int64_t(ph) > 900000)
        return result;

    const size_t nPx = size_t(pw) * size_t(ph);
    std::vector<unsigned char> lum(nPx);
    for (int y = 0; y < ph; ++y) {
        const auto* row = &image.bgra[(size_t(y0 + y) * size_t(image.width) + size_t(x0)) * 4];
        auto* dst = &lum[size_t(y) * size_t(pw)];
        for (int x = 0; x < pw; ++x) {
            const auto* p = row + size_t(x) * 4;
            dst[x] = static_cast<unsigned char>((int(p[2]) * 30 + int(p[1]) * 59 + int(p[0]) * 11) / 100);
        }
    }

    std::vector<int> ring;
    ring.reserve(size_t(pw) * 2 + size_t(ph) * 2);
    size_t ringNonW = 0, ringNonB = 0;
    for (int x = 0; x < pw; ++x) {
        const int lt = lum[size_t(x)];
        const int lb = lum[size_t(ph - 1) * size_t(pw) + size_t(x)];
        ring.push_back(lt);
        ring.push_back(lb);
        ringNonW += (lt < 210) + (lb < 210);
        ringNonB += (lt > 50) + (lb > 50);
    }
    for (int y = 0; y < ph; ++y) {
        const int ll = lum[size_t(y) * size_t(pw)];
        const int lr = lum[size_t(y) * size_t(pw) + size_t(pw - 1)];
        ring.push_back(ll);
        ring.push_back(lr);
        ringNonW += (ll < 210) + (lr < 210);
        ringNonB += (ll > 50) + (lr > 50);
    }
    const float nonWFrac = ring.empty() ? 0.f : float(ringNonW) / float(ring.size());
    const float nonBFrac = ring.empty() ? 0.f : float(ringNonB) / float(ring.size());
    size_t ringPureWhite = 0;
    for (int v : ring)
        if (v >= 235)
            ++ringPureWhite;
    const float ringWhiteFrac = ring.empty() ? 0.f : float(ringPureWhite) / float(ring.size());
    if (!ring.empty()) {
        std::sort(ring.begin(), ring.end());
        const int p10 = ring[ring.size() / 10];
        const int p90 = ring[ring.size() * 9 / 10];
        result.complexBackground = (p90 - p10) >= 45;
    }

    const int il0 = int(clipped.left) - x0;
    const int it0 = int(clipped.top) - y0;
    const int il1 = int(clipped.right) - x0;
    const int it1 = int(clipped.bottom) - y0;

    // Detect halftone dot screentone strictly from high-density tiny dots in the exterior ring.
    std::vector<unsigned char> dotMask(nPx, 0);
    std::vector<unsigned char> halftoneBg(nPx, 0);
    size_t extDots = 0;
    {
        std::vector<unsigned char> seen(nPx, 0);
        std::vector<int> stack;
        std::vector<int> comp;
        stack.reserve(32);
        comp.reserve(32);
        for (int y = 0; y < ph; ++y) {
            for (int x = 0; x < pw; ++x) {
                const int idx = y * pw + x;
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
                    const int cx = cur % pw, cy = cur / pw;
                    mnx = std::min(mnx, cx);
                    mxx = std::max(mxx, cx);
                    mny = std::min(mny, cy);
                    mxy = std::max(mxy, cy);
                    static constexpr int kDx[4]{-1, 1, 0, 0};
                    static constexpr int kDy[4]{0, 0, -1, 1};
                    for (int d = 0; d < 4; ++d) {
                        const int nx = cx + kDx[d], ny = cy + kDy[d];
                        if (nx < 0 || nx >= pw || ny < 0 || ny >= ph)
                            continue;
                        const int ni = ny * pw + nx;
                        if (!seen[size_t(ni)] && lum[size_t(ni)] < 185) {
                            seen[size_t(ni)] = 1;
                            stack.push_back(ni);
                        }
                    }
                }
                if (comp.size() <= 20 && (mxx - mnx) <= 5 && (mxy - mny) <= 5) {
                    const int mx = (mnx + mxx) / 2, my = (mny + mxy) / 2;
                    if (!(mx >= il0 && mx < il1 && my >= it0 && my < it1))
                        ++extDots;
                    for (int ci : comp)
                        dotMask[size_t(ci)] = 1;
                }
            }
        }
        const size_t extArea = std::max<size_t>(1, nPx - size_t(rw) * size_t(rh));
        if (extDots >= 20 && float(extDots) / float(extArea) >= 0.004f) {
            result.halftoneBackground = true;
            result.complexBackground = true;
            std::vector<unsigned char> dil(nPx, 0);
            for (int y = 0; y < ph; ++y) {
                for (int x = 0; x < pw; ++x) {
                    if (!dotMask[size_t(y) * size_t(pw) + size_t(x)])
                        continue;
                    for (int dy = -2; dy <= 2; ++dy) {
                        const int ny = y + dy;
                        if (ny < 0 || ny >= ph)
                            continue;
                        for (int dx = -2; dx <= 2; ++dx) {
                            if (dx * dx + dy * dy > 5)
                                continue;
                            const int nx = x + dx;
                            if (nx >= 0 && nx < pw)
                                dil[size_t(ny) * size_t(pw) + size_t(nx)] = 1;
                        }
                    }
                }
            }
            for (int y = 0; y < ph; ++y) {
                for (int x = 0; x < pw; ++x) {
                    const size_t idx = size_t(y) * size_t(pw) + size_t(x);
                    if (dotMask[idx]) {
                        halftoneBg[idx] = 1;
                        continue;
                    }
                    if (!dil[idx])
                        continue;
                    bool allDil = true;
                    for (int dy = -1; dy <= 1 && allDil; ++dy) {
                        const int ny = y + dy;
                        if (ny < 0 || ny >= ph) {
                            allDil = false;
                            break;
                        }
                        for (int dx = -1; dx <= 1; ++dx) {
                            const int nx = x + dx;
                            if (nx < 0 || nx >= pw || !dil[size_t(ny) * size_t(pw) + size_t(nx)]) {
                                allDil = false;
                                break;
                            }
                        }
                    }
                    if (allDil)
                        halftoneBg[idx] = 1;
                }
            }
        }
    }

    struct PolarityEval {
        bool valid{};
        float outFrac{};
        float cellFrac{};
        float areaRatio{};
        float nearFrac{};
        float barNearEnc{1.f};
        float coreNearBar{1.f};
        float radius{};
        float haloContrast{};
        COLORREF coreColor{};
        COLORREF haloColor{};
        float coreWidth{};
    };

    auto evalPolarity = [&](bool darkCore) -> PolarityEval {
        PolarityEval ev;
        std::vector<unsigned char> barrier(nPx, 0);
        std::vector<unsigned char> core(nPx, 0);
        const int barThresh = darkCore ? (result.halftoneBackground ? 200 : 190) : 75;
        for (size_t i = 0; i < nPx; ++i) {
            if (darkCore) {
                barrier[i] = (lum[i] >= barThresh && !halftoneBg[i]) ? 1 : 0;
                core[i] = (lum[i] <= 115) ? 1 : 0;
            } else {
                barrier[i] = (lum[i] <= barThresh) ? 1 : 0;
                core[i] = (lum[i] >= 165) ? 1 : 0;
            }
        }
        std::vector<unsigned char> outside(nPx, 0);
        std::vector<int> q;
        q.reserve(nPx / 2);
        auto seedOut = [&](int x, int y) {
            const int idx = y * pw + x;
            if (!outside[size_t(idx)] && !barrier[size_t(idx)]) {
                outside[size_t(idx)] = 1;
                q.push_back(idx);
            }
        };
        for (int x = 0; x < pw; ++x) {
            seedOut(x, 0);
            seedOut(x, ph - 1);
        }
        for (int y = 0; y < ph; ++y) {
            seedOut(0, y);
            seedOut(pw - 1, y);
        }
        static constexpr int kDx[4]{-1, 1, 0, 0};
        static constexpr int kDy[4]{0, 0, -1, 1};
        for (size_t head = 0; head < q.size(); ++head) {
            const int cur = q[head];
            const int cx = cur % pw, cy = cur / pw;
            for (int d = 0; d < 4; ++d) {
                const int nx = cx + kDx[d], ny = cy + kDy[d];
                if (nx < 0 || nx >= pw || ny < 0 || ny >= ph)
                    continue;
                const int ni = ny * pw + nx;
                if (!outside[size_t(ni)] && !barrier[size_t(ni)]) {
                    outside[size_t(ni)] = 1;
                    q.push_back(ni);
                }
            }
        }
        ev.outFrac = float(q.size()) / float(nPx);
        if (ev.outFrac < 0.08f)
            return ev;
        // Genuine floating halos follow individual letter contours, so `outside` enters between
        // glyphs inside [il0..il1, it0..it1] (35-75%). Solid white UI tabs/pills or uniform dark
        // dialog boxes have ~0% `outside` inside the tight text rectangle and must never trigger
        // floating-halo exemplar inpainting.
        if (!result.halftoneBackground) {
            size_t inBoxOut = 0;
            const size_t inBoxArea = size_t(rw) * size_t(rh);
            for (int y = it0; y < it1; ++y)
                for (int x = il0; x < il1; ++x)
                    if (outside[size_t(y) * size_t(pw) + size_t(x)])
                        ++inBoxOut;
            if (inBoxArea > 0 && inBoxOut * 100 < inBoxArea * 4)
                return ev;
        }
        // On a dark UI dialog with tight vertical line spacing (e.g. FGO yellow notices),
        // `outside` can leak in solely from bright neighbor text above/below while the entire
        // dark left/right dialog surface stays barrier. Require the dark halo to terminate into
        // `outside` along the clean side margins of the line.
        if (!darkCore) {
            size_t sideOut = 0, sideTot = 0;
            if (rw > rh) {
                for (int y = it0; y < it1; ++y) {
                    sideOut += outside[size_t(y) * size_t(pw)] ? 1 : 0;
                    sideOut += outside[size_t(y) * size_t(pw) + size_t(pw - 1)] ? 1 : 0;
                    sideTot += 2;
                }
            } else {
                for (int x = il0; x < il1; ++x) {
                    sideOut += outside[size_t(x)] ? 1 : 0;
                    sideOut += outside[size_t(ph - 1) * size_t(pw) + size_t(x)] ? 1 : 0;
                    sideTot += 2;
                }
            }
            if (sideTot > 0 && sideOut * 100 < sideTot * 15)
                return ev;
        }

        std::vector<short> dist(nPx, 99);
        q.clear();
        std::vector<int> outBorderLums, barBorderLums;
        outBorderLums.reserve(512);
        barBorderLums.reserve(512);
        for (int y = 0; y < ph; ++y) {
            for (int x = 0; x < pw; ++x) {
                const int idx = y * pw + x;
                if (!barrier[size_t(idx)])
                    continue;
                bool touches = false;
                for (int d = 0; d < 4; ++d) {
                    const int nx = x + kDx[d], ny = y + kDy[d];
                    if (nx >= 0 && nx < pw && ny >= 0 && ny < ph &&
                        outside[size_t(ny * pw + nx)]) {
                        touches = true;
                        outBorderLums.push_back(lum[size_t(ny * pw + nx)]);
                    }
                }
                if (touches) {
                    dist[size_t(idx)] = 1;
                    q.push_back(idx);
                    barBorderLums.push_back(lum[size_t(idx)]);
                }
            }
        }
        if (q.empty() || outBorderLums.empty() || barBorderLums.empty())
            return ev;
        // Bridge 1px anti-aliased transition pixels trapped inside an enclosed halo so sharp
        // high-resolution scans do not block geodesic distance walks between glyph core and halo.
        auto isHaloWalkable = [&](size_t idx) -> bool {
            return barrier[idx] != 0 || (!outside[idx] && !core[idx]);
        };
        for (size_t head = 0; head < q.size(); ++head) {
            const int cur = q[head];
            const short nd = short(dist[size_t(cur)] + 1);
            if (nd > 12)
                continue;
            const int cx = cur % pw, cy = cur / pw;
            for (int d = 0; d < 4; ++d) {
                const int nx = cx + kDx[d], ny = cy + kDy[d];
                if (nx < 0 || nx >= pw || ny < 0 || ny >= ph)
                    continue;
                const int ni = ny * pw + nx;
                if (isHaloWalkable(size_t(ni)) && dist[size_t(ni)] > nd) {
                    dist[size_t(ni)] = nd;
                    q.push_back(ni);
                }
            }
        }
        std::sort(barBorderLums.begin(), barBorderLums.end());
        std::sort(outBorderLums.begin(), outBorderLums.end());
        const float barMed = float(barBorderLums[barBorderLums.size() / 2]);
        if (darkCore) {
            double outMean = 0.0;
            for (int v : outBorderLums)
                outMean += v;
            outMean /= double(outBorderLums.size());
            ev.haloContrast = barMed - float(outMean);
        } else {
            ev.haloContrast = float(outBorderLums[outBorderLums.size() / 2]) - barMed;
        }

        size_t encCnt = 0, barCnt = 0, coreTouchingBar = 0;
        std::vector<int> encDists;
        encDists.reserve(size_t(rw) * size_t(rh) / 4);
        std::vector<int> coreR, coreG, coreB;
        std::vector<int> rowSpans;
        const bool vert = rh > rw;
        if (vert)
            rowSpans.reserve(size_t(rh));
        for (int y = it0; y < it1; ++y) {
            int rowMinX = il1, rowMaxX = il0 - 1, rowEnc = 0;
            for (int x = il0; x < il1; ++x) {
                const size_t idx = size_t(y) * size_t(pw) + size_t(x);
                if (barrier[idx])
                    ++barCnt;
                if (!outside[idx] && core[idx]) {
                    ++encCnt;
                    ++rowEnc;
                    rowMinX = std::min(rowMinX, x);
                    rowMaxX = std::max(rowMaxX, x);
                    const auto* p =
                        &image.bgra[(size_t(y0 + y) * size_t(image.width) + size_t(x0 + x)) * 4];
                    coreR.push_back(p[2]);
                    coreG.push_back(p[1]);
                    coreB.push_back(p[0]);
                    bool nearDirectBar = false;
                    for (int dy = -2; dy <= 2 && !nearDirectBar; ++dy) {
                        const int ny = y + dy;
                        if (ny < 0 || ny >= ph)
                            continue;
                        for (int dx = -2; dx <= 2; ++dx) {
                            const int nx = x + dx;
                            if (nx >= 0 && nx < pw && barrier[size_t(ny) * size_t(pw) + size_t(nx)]) {
                                nearDirectBar = true;
                                break;
                            }
                        }
                    }
                    if (nearDirectBar)
                        ++coreTouchingBar;
                    short bestD = 99;
                    for (int d = 0; d < 4; ++d) {
                        const int nx = x + kDx[d], ny = y + kDy[d];
                        if (nx >= 0 && nx < pw && ny >= 0 && ny < ph) {
                            const size_t ni = size_t(ny) * size_t(pw) + size_t(nx);
                            if (isHaloWalkable(ni) && dist[ni] < bestD)
                                bestD = dist[ni];
                        }
                    }
                    if (bestD < 99)
                        encDists.push_back(bestD);
                }
            }
            if (vert && rowEnc >= 2 && rowMaxX >= rowMinX)
                rowSpans.push_back(rowMaxX - rowMinX + 1);
        }
        if (encCnt < 12 || barCnt < 20 || encDists.size() < 8)
            return ev;
        ev.coreNearBar = float(coreTouchingBar) / float(encCnt);
        size_t nearCnt = 0;
        for (int d : encDists)
            if (d <= 10)
                ++nearCnt;
        std::sort(encDists.begin(), encDists.end());
        ev.nearFrac = float(nearCnt) / float(encDists.size());
        ev.radius = float(encDists[encDists.size() / 2]);
        ev.areaRatio = float(encCnt) / float(barCnt);
        {
            // Distinguish genuine halos wrapping glyphs from plain light/dark letters whose closed
            // counters (e.g. o, e, a, 口, 目) enclose small background holes: on a real halo, nearly
            // all halo barrier pixels near the exterior lie immediately around an enclosed core.
            const short maxReach = short(std::clamp(int(std::ceil(ev.radius)) + 3, 5, 12));
            std::vector<short> encDist(nPx, 99);
            q.clear();
            for (int y = it0; y < it1; ++y)
                for (int x = il0; x < il1; ++x) {
                    const int idx = y * pw + x;
                    if (!outside[size_t(idx)] && core[size_t(idx)]) {
                        encDist[size_t(idx)] = 0;
                        q.push_back(idx);
                    }
                }
            for (size_t head = 0; head < q.size(); ++head) {
                const int cur = q[head];
                const short nd = short(encDist[size_t(cur)] + 1);
                if (nd > maxReach)
                    continue;
                const int cx = cur % pw, cy = cur / pw;
                for (int d = 0; d < 4; ++d) {
                    const int nx = cx + kDx[d], ny = cy + kDy[d];
                    if (nx < 0 || nx >= pw || ny < 0 || ny >= ph)
                        continue;
                    const int ni = ny * pw + nx;
                    if (isHaloWalkable(size_t(ni)) && encDist[size_t(ni)] > nd) {
                        encDist[size_t(ni)] = nd;
                        q.push_back(ni);
                    }
                }
            }
            size_t nearBar = 0, localBar = 0;
            for (int y = it0; y < it1; ++y)
                for (int x = il0; x < il1; ++x) {
                    const size_t idx = size_t(y) * size_t(pw) + size_t(x);
                    if (barrier[idx] && (!darkCore || dist[idx] <= maxReach)) {
                        ++localBar;
                        if (encDist[idx] <= maxReach)
                            ++nearBar;
                    }
                }
            ev.barNearEnc = localBar > 0 ? float(nearBar) / float(localBar) : 0.f;
        }

        const int span = vert ? rh : rw;
        const int step = std::max(8, vert ? rw : rh);
        const int nCells = std::max(1, span / step);
        int occ = 0, hit = 0;
        for (int c = 0; c < nCells; ++c) {
            const int s0 = c * span / nCells;
            const int s1 = (c + 1) * span / nCells;
            size_t cb = 0, ce = 0;
            if (vert) {
                for (int y = it0 + s0; y < it0 + s1; ++y)
                    for (int x = il0; x < il1; ++x) {
                        const size_t idx = size_t(y) * size_t(pw) + size_t(x);
                        cb += barrier[idx];
                        ce += (!outside[idx] && core[idx]) ? 1 : 0;
                    }
            } else {
                for (int y = it0; y < it1; ++y)
                    for (int x = il0 + s0; x < il0 + s1; ++x) {
                        const size_t idx = size_t(y) * size_t(pw) + size_t(x);
                        cb += barrier[idx];
                        ce += (!outside[idx] && core[idx]) ? 1 : 0;
                    }
            }
            if (cb >= 10) {
                ++occ;
                if (ce >= std::max<size_t>(5, cb * 6 / 100))
                    ++hit;
            }
        }
        ev.cellFrac = float(hit) / float(std::max(1, occ));

        std::sort(coreR.begin(), coreR.end());
        std::sort(coreG.begin(), coreG.end());
        std::sort(coreB.begin(), coreB.end());
        const size_t cPick = darkCore ? coreR.size() / 4 : (coreR.size() * 3) / 4;
        ev.coreColor = RGB(coreR[cPick], coreG[cPick], coreB[cPick]);

        std::vector<int> haloR, haloG, haloB;
        const int maxHaloD = int(std::ceil(ev.radius)) + 2;
        for (int y = it0; y < it1; ++y)
            for (int x = il0; x < il1; ++x) {
                const size_t idx = size_t(y) * size_t(pw) + size_t(x);
                if (barrier[idx] && dist[idx] <= maxHaloD) {
                    const auto* p =
                        &image.bgra[(size_t(y0 + y) * size_t(image.width) + size_t(x0 + x)) * 4];
                    haloR.push_back(p[2]);
                    haloG.push_back(p[1]);
                    haloB.push_back(p[0]);
                }
            }
        if (!haloR.empty()) {
            std::sort(haloR.begin(), haloR.end());
            std::sort(haloG.begin(), haloG.end());
            std::sort(haloB.begin(), haloB.end());
            const size_t hPick = darkCore ? (haloR.size() * 3) / 4 : haloR.size() / 4;
            ev.haloColor = RGB(haloR[hPick], haloG[hPick], haloB[hPick]);
        } else {
            ev.haloColor = darkCore ? RGB(255, 255, 255) : RGB(10, 10, 10);
        }
        if (!rowSpans.empty()) {
            std::sort(rowSpans.begin(), rowSpans.end());
            ev.coreWidth = float(rowSpans[(rowSpans.size() * 82) / 100]);
        }
        ev.valid = true;
        return ev;
    };

    const bool flatWhitePaper =
        !result.halftoneBackground &&
        ((nonWFrac < 0.22f && !result.complexBackground) || ringWhiteFrac >= 0.72f);
    const PolarityEval w = (nonWFrac >= 0.25f || result.halftoneBackground) ? evalPolarity(true) : PolarityEval{};
    const PolarityEval b = (nonBFrac >= 0.25f) ? evalPolarity(false) : PolarityEval{};
    const bool wOk = w.valid && w.cellFrac >= 0.65f && w.areaRatio >= 0.14f && w.areaRatio <= 1.25f &&
                     w.nearFrac >= 0.45f && w.barNearEnc >= 0.55f &&
                     (w.haloContrast >= 35.f || (result.halftoneBackground && w.haloContrast >= 15.f));
    // Guard LightCoreDarkHalo against (1) white text inside a colored chat bubble on a dark
    // background (core does not directly touch the dark barrier -> low coreNearBar) and
    // (2) plain black-on-white letters with closed loops ("B. 63°", "D. 67°") on flat white paper.
    const bool bOk = b.valid && (!flatWhitePaper || std::min(rw, rh) >= 44) && b.coreNearBar >= 0.62f &&
                     b.cellFrac >= (flatWhitePaper ? 0.90f : 0.72f) &&
                     b.areaRatio >= (flatWhitePaper ? 0.55f : 0.22f) && b.areaRatio <= 0.95f &&
                     b.nearFrac >= 0.50f &&
                     b.barNearEnc >= (flatWhitePaper ? 0.82f : 0.62f) && b.radius >= 2.0f &&
                     (b.haloContrast >= 35.f ||
                      (b.haloContrast >= 22.f && b.areaRatio >= 0.30f && b.cellFrac >= 0.85f));
    if (wOk && (!bOk || w.outFrac * w.haloContrast >= b.outFrac * b.haloContrast)) {
        result.kind = TextHaloKind::DarkCoreLightHalo;
        result.coreColor = w.coreColor;
        result.haloColor = w.haloColor;
        result.haloRadius = std::clamp(w.radius, 2.f, 7.f);
        result.coreWidthEstimate = w.coreWidth;
    } else if (bOk) {
        result.kind = TextHaloKind::LightCoreDarkHalo;
        result.coreColor = b.coreColor;
        result.haloColor = b.haloColor;
        result.haloRadius = std::clamp(b.radius, 2.f, 7.f);
        result.coreWidthEstimate = b.coreWidth;
    }
    return result;
}
TextHaloInfo AnalyzeRegionHalo(const Image& image, const std::vector<RECT>& lines, RECT rect) {
    if (lines.empty())
        return AnalyzeLineHalo(image, rect);
    size_t darkCoreVotes = 0, lightCoreVotes = 0;
    std::vector<TextHaloInfo> darkInfos, lightInfos;
    bool complexBg = false, halftoneBg = false;
    for (const RECT& ln : lines) {
        if (!Valid(ln))
            continue;
        auto h = AnalyzeLineHalo(image, ln);
        complexBg = complexBg || h.complexBackground;
        halftoneBg = halftoneBg || h.halftoneBackground;
        if (h.kind == TextHaloKind::DarkCoreLightHalo) {
            ++darkCoreVotes;
            darkInfos.push_back(h);
        } else if (h.kind == TextHaloKind::LightCoreDarkHalo) {
            ++lightCoreVotes;
            lightInfos.push_back(h);
        }
    }
    TextHaloInfo out;
    out.complexBackground = complexBg;
    out.halftoneBackground = halftoneBg;
    const auto aggregate = [&](const std::vector<TextHaloInfo>& items, TextHaloKind kind) {
        out.kind = kind;
        std::vector<float> radii, coreWidths;
        std::vector<int> cr, cg, cb, hr, hg, hb;
        for (const auto& it : items) {
            radii.push_back(it.haloRadius);
            if (it.coreWidthEstimate > 0.f)
                coreWidths.push_back(it.coreWidthEstimate);
            cr.push_back(GetRValue(it.coreColor));
            cg.push_back(GetGValue(it.coreColor));
            cb.push_back(GetBValue(it.coreColor));
            hr.push_back(GetRValue(it.haloColor));
            hg.push_back(GetGValue(it.haloColor));
            hb.push_back(GetBValue(it.haloColor));
        }
        std::sort(radii.begin(), radii.end());
        std::sort(cr.begin(), cr.end());
        std::sort(cg.begin(), cg.end());
        std::sort(cb.begin(), cb.end());
        std::sort(hr.begin(), hr.end());
        std::sort(hg.begin(), hg.end());
        std::sort(hb.begin(), hb.end());
        out.haloRadius = radii[radii.size() / 2];
        out.coreColor = RGB(cr[cr.size() / 2], cg[cg.size() / 2], cb[cb.size() / 2]);
        out.haloColor = RGB(hr[hr.size() / 2], hg[hg.size() / 2], hb[hb.size() / 2]);
        if (!coreWidths.empty()) {
            std::sort(coreWidths.begin(), coreWidths.end());
            out.coreWidthEstimate = coreWidths[coreWidths.size() / 2];
        }
    };
    const bool enoughLightVotes =
        lightCoreVotes > 0 && (lines.size() < 3 || lightCoreVotes >= 2 || lightCoreVotes * 3 >= lines.size());
    if (darkCoreVotes > 0 && darkCoreVotes >= lightCoreVotes)
        aggregate(darkInfos, TextHaloKind::DarkCoreLightHalo);
    else if (enoughLightVotes)
        aggregate(lightInfos, TextHaloKind::LightCoreDarkHalo);
    return out;
}
std::vector<TextRegion> GroupTextLines(std::vector<TextLine> lines, const Image& image) {
    if (image.width <= 0 || image.height <= 0 || image.bgra.size() != size_t(image.width) * image.height * 4)
        return {};
    const RECT bounds{0, 0, image.width, image.height};
    for (auto& line : lines) {
        RECT clipped{};
        IntersectRect(&clipped, &line.rect, &bounds);
        line.rect = clipped;
    }
    std::erase_if(lines, [](const TextLine& l) { return !Valid(l.rect) || l.text.empty(); });
    // A detector may also return a small icon inside an expanded text line. It
    // must not become a second protected region that hides the readable passage.
    for (size_t i = 0; i < lines.size();) {
        bool redundant = false;
        for (size_t j = 0; j < lines.size(); ++j) {
            if (i == j || lines[j].confidence < .65f || lines[i].confidence >= .65f)
                continue;
            RECT overlap{};
            const auto a = lines[i].rect, b = lines[j].rect;
            const bool unread = IsUnreadText(lines[i].text);
            if (IntersectRect(&overlap, &a, &b) &&
                Width(overlap) * Height(overlap) >= (unread ? .45f : .65f) * Width(a) * Height(a) &&
                Width(a) < Width(b) * .4f) {
                redundant = true;
                break;
            }
        }
        if (redundant)
            lines.erase(lines.begin() + i);
        else
            ++i;
    }
    const bool allUnread =
        std::all_of(lines.begin(), lines.end(), [](const TextLine& l) { return IsUnreadText(l.text); });
    // A list marker and its text can be detected as two slightly overlapping boxes, and a short
    // caption or prose line can arrive as several word fragments whose tight ink bounds vary between
    // x-height ("man", "ever") and ascender+descender height ("bad news,", "mapped").
    // Run a fixed-point merge preferring the closest horizontal neighbor on each step, and assemble
    // constituent fragments strictly in horizontal reading order so top-jitter never scrambles words.
    struct LineGroup {
        std::vector<TextLine> parts;
        RECT rect{};
        float confidence{1.f};
        bool unread{};
        LineAppearance app{};
        LineAppearance leftApp{};
        LineAppearance rightApp{};
        std::pair<LONG, LONG> inkSpan{};
        OrientedBox obb{};
    };
    std::vector<LineGroup> groups;
    groups.reserve(lines.size());
    for (auto& line : lines) {
        LineGroup g;
        g.rect = line.rect;
        g.confidence = line.confidence;
        g.unread = IsUnreadText(line.text);
        g.app = MeasureLineAppearance(image, line.rect);
        g.leftApp = g.app;
        g.rightApp = g.app;
        g.inkSpan = HorizontalInkSpan(image, line.rect, g.app);
        g.obb = line.obb;
        g.parts.push_back(std::move(line));
        groups.push_back(std::move(g));
    }
    auto canMergeHorizontal = [&](const LineGroup& ga, const LineGroup& gb, LONG& outGap) -> bool {
        if (!allUnread && (ga.unread || gb.unread))
            return false;
        if (ga.obb.valid() || gb.obb.valid()) {
            const float angA = ga.obb.valid() ? ga.obb.angleDeg : 0.f;
            const float angB = gb.obb.valid() ? gb.obb.angleDeg : 0.f;
            if (std::abs(angA - angB) > 8.f)
                return false;
        }
        const RECT a = ga.rect, b = gb.rect;
        // A vertical column is its own reading unit: joining columns side by side would splice
        // separate lines of dialogue together, and same-column rows are joined by the passage
        // pass below. Exempt a single narrow ASCII word/letter (e.g. "I", "i", "a") next to a
        // wide horizontal word on the same row.
        auto isNarrowInlineAscii = [](const LineGroup& g, const RECT& peer) -> bool {
            if (g.parts.size() != 1 || Width(peer) < Height(peer) * 3 / 2)
                return false;
            if (Width(g.rect) > 16 || Height(g.rect) > std::max<LONG>(32, LONG(Height(peer) * 1.25f)))
                return false;
            const auto& t = g.parts.front().text;
            size_t nonSp = 0;
            for (unsigned char c : t) {
                if (c == ' ' || c == '\t')
                    continue;
                if (c < 0x21 || c > 0x7E)
                    return false;
                ++nonSp;
            }
            return nonSp >= 1 && nonSp <= 2;
        };
        if ((Height(a) > Width(a) * 3 / 2 && !isNarrowInlineAscii(ga, b)) ||
            (Height(b) > Width(b) * 3 / 2 && !isNarrowInlineAscii(gb, a)))
            return false;
        const LONG minH = std::min(Height(a), Height(b));
        const LONG maxH = std::max(Height(a), Height(b));
        if (minH <= 0 || maxH > LONG(std::lround(minH * 2.15f)))
            return false;
        // Never merge two baseline-aligned boxes with a true font-size jump (e.g. a 20 px bold KPI
        // number next to a 10 px unit/delta caption, even when a descender like 'g' in "Core height"
        // narrows maxH/minH below 1.4x): require non-overlapping separation, matching baseline, and a
        // genuine top drop on the shorter box so same-line overlapping Arabic fragments and lowercase
        // Cyrillic/Latin units ("14,2 мс", "Build 3.4") still merge cleanly.
        const LONG horizGap = (a.left <= b.left) ? (b.left - a.right) : (a.left - b.right);
        const bool aShorter = Height(a) < Height(b);
        const bool bShorter = Height(b) < Height(a);
        const LONG shorterTopDrop =
            aShorter ? (a.top - b.top) : (bShorter ? (b.top - a.top) : std::abs(a.top - b.top));
        const bool baselineClose =
            std::abs(a.bottom - b.bottom) <= std::max<LONG>(5, LONG(std::lround(maxH * .24f)));
        const bool baselineScaleCliff =
            horizGap >= 0 && baselineClose &&
            ((maxH > LONG(std::lround(minH * 1.40f)) &&
              shorterTopDrop >= std::max<LONG>(5, LONG(std::lround(maxH * .30f)))) ||
             (maxH >= 15 && shorterTopDrop >= std::max<LONG>(5, LONG(std::lround(maxH * .32f)))));
        if (baselineScaleCliff) {
            const auto& shorterGrp = aShorter ? ga : (bShorter ? gb : (a.top >= b.top ? ga : gb));
            const auto& tallerGrp = (&shorterGrp == &ga) ? gb : ga;
            auto groupHasDigit = [](const LineGroup& grp) {
                for (const auto& part : grp.parts)
                    for (unsigned char c : part.text)
                        if (c >= '0' && c <= '9')
                            return true;
                return false;
            };
            auto hasFullCapOrAscender = [](const LineGroup& grp) {
                for (const auto& part : grp.parts) {
                    for (size_t i = 0; i < part.text.size();) {
                        const char32_t cp = NextCodePoint(part.text, i);
                        const bool latinAsc =
                            (cp >= U'A' && cp <= U'Z') || (cp >= U'0' && cp <= U'9') || cp == U'b' ||
                            cp == U'd' || cp == U'f' || cp == U'h' || cp == U'k' || cp == U'l' || cp == U't';
                        const bool cyrUpper = (cp >= 0x0400 && cp <= 0x042F);
                        // Exclude Arabic (0x0600..0x06FF) whose short x-height words without alif/lam
                        // naturally sit 4-6 px lower at top than neighboring tall-stem words.
                        const bool nonAlphaTall = (cp >= 0x0900);
                        if (latinAsc || cyrUpper || nonAlphaTall)
                            return true;
                    }
                }
                return false;
            };
            if ((maxH >= 20 || groupHasDigit(tallerGrp)) && hasFullCapOrAscender(shorterGrp))
                return false;
        }
        const LONG vOverlap = std::min(a.bottom, b.bottom) - std::max(a.top, b.top);
        const LONG centreA = (a.top + a.bottom) / 2, centreB = (b.top + b.bottom) / 2;
        const bool tightHeight = maxH <= LONG(std::lround(minH * 1.30f));
        if (tightHeight) {
            if (std::abs(centreA - centreB) > std::max<LONG>(3, minH / 3) || vOverlap < minH * .55f)
                return false;
        } else {
            const bool sharedBaseline = std::abs(a.bottom - b.bottom) <= std::max<LONG>(4, LONG(std::lround(maxH * .30f)));
            const bool sharedCapTop = std::abs(a.top - b.top) <= std::max<LONG>(4, LONG(std::lround(maxH * .30f)));
            const bool sharedCentre = std::abs(centreA - centreB) <= std::max<LONG>(4, LONG(std::lround(maxH * .28f)));
            const float reqOverlap = maxH > LONG(std::lround(minH * 1.85f)) ? .80f : .72f;
            if (vOverlap < minH * reqOverlap || (!sharedBaseline && !sharedCapTop && !sharedCentre))
                return false;
        }
        const bool aFirst = a.left <= b.left;
        const RECT leftRect = aFirst ? a : b;
        const RECT rightRect = aFirst ? b : a;
        const auto& leftApp = aFirst ? ga.rightApp : gb.rightApp;
        const auto& rightApp = aFirst ? gb.leftApp : ga.leftApp;
        const auto leftInk = aFirst ? ga.inkSpan : gb.inkSpan;
        const auto rightInk = aFirst ? gb.inkSpan : ga.inkSpan;
        const LONG gap = rightRect.left - leftRect.right;
        const LONG inkGap = rightInk.first - leftInk.second;
        const LONG refH = tightHeight ? minH : LONG(std::lround((minH + maxH) * .5f));
        const auto& leftGrp = aFirst ? ga : gb;
        const auto& rightGrp = aFirst ? gb : ga;
        auto groupText = [](const LineGroup& grp) {
            std::string t;
            for (const auto& p : grp.parts) {
                if (!t.empty())
                    t += ' ';
                t += p.text;
            }
            return t;
        };
        const std::string lText = groupText(leftGrp);
        const std::string rText = groupText(rightGrp);
        auto trimView = [](std::string_view sv) {
            while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t'))
                sv.remove_prefix(1);
            while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t'))
                sv.remove_suffix(1);
            return sv;
        };
        const std::string_view lTrim = trimView(lText), rTrim = trimView(rText);
        // Full-width CJK punctuation/brackets carry ~0.5 em built-in optical padding inside
        // their glyph box, widening inkGap on continuous Japanese/Chinese lines (also match
        // ASCII '['/']' when OCR misreads CJK corner brackets adjacent to CJK characters).
        auto hasCjkChar = [](std::string_view sv) {
            for (size_t k = 0; k < sv.size();) {
                const char32_t cp = NextCodePoint(sv, k);
                if ((cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x3400 && cp <= 0x9FFF) ||
                    (cp >= 0xAC00 && cp <= 0xD7AF))
                    return true;
            }
            return false;
        };
        auto endsCjkBracket = [&](std::string_view sv) {
            constexpr std::string_view kClose[] = {"」", "』", "】", "）", "》", "、", "。"};
            for (auto k : kClose)
                if (sv.size() >= k.size() && sv.substr(sv.size() - k.size()) == k)
                    return true;
            return !sv.empty() && sv.back() == ']' && (hasCjkChar(lTrim) || hasCjkChar(rTrim));
        };
        auto startsCjkBracket = [&](std::string_view sv) {
            constexpr std::string_view kOpen[] = {"「", "『", "【", "（", "《"};
            for (auto k : kOpen)
                if (sv.size() >= k.size() && sv.substr(0, k.size()) == k)
                    return true;
            return !sv.empty() && sv.front() == '[' && (hasCjkChar(lTrim) || hasCjkChar(rTrim));
        };
        const bool cjkBracketJoin = endsCjkBracket(lTrim) || startsCjkBracket(rTrim);
        // Justified prose lines (e.g. legal/newspaper columns) can have word spaces of 0.7..0.95*maxH.
        // Detect alphabetic word-to-lowercase-word prose continuation without ever touching numeric
        // or capitalized table columns.
        auto hasAlpha = [](std::string_view sv) {
            for (unsigned char c : sv)
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
                    return true;
            return false;
        };
        auto hasDigit = [](std::string_view sv) {
            for (unsigned char c : sv)
                if (c >= '0' && c <= '9')
                    return true;
            return false;
        };
        const bool rightStartsLower =
            !rTrim.empty() && ((rTrim.front() >= 'a' && rTrim.front() <= 'z') ||
                               (rTrim.front() == '(' && rTrim.size() >= 2 &&
                                rTrim[1] >= 'a' && rTrim[1] <= 'z'));
        const bool leftEndsWord =
            !lTrim.empty() && ((lTrim.back() >= 'a' && lTrim.back() <= 'z') || lTrim.back() == ',' ||
                               lTrim.back() == ')' || lTrim.back() == '-');
        const bool justifiedProseJoin =
            tightHeight && rightStartsLower && leftEndsWord && hasAlpha(lTrim) && hasAlpha(rTrim) &&
            !hasDigit(rTrim) && !EndsSentence(lTrim);
        const LONG maxInkGap =
            cjkBracketJoin
                ? std::max<LONG>(14, LONG(std::lround(maxH * 1.95f)))
                : (justifiedProseJoin ? std::max<LONG>(12, LONG(std::lround(maxH * 1.38f)))
                                      : std::max<LONG>(8, LONG(std::lround(refH * (tightHeight ? 1.15f : 1.05f)))));
        const LONG maxBoxGap =
            cjkBracketJoin
                ? std::max<LONG>(6, LONG(std::lround(maxH * 1.05f)))
                : (justifiedProseJoin ? std::max<LONG>(8, LONG(std::lround(maxH * .94f)))
                                      : std::max<LONG>(4, LONG(std::lround(refH * (tightHeight ? .68f : .75f)))));
        auto chromaOf = [](int r, int g, int b) {
            return std::max({r, g, b}) - std::min({r, g, b});
        };
        auto lumOf = [](int r, int g, int b) { return (r * 3 + g * 6 + b) / 10; };
        const int bgStep = (leftApp.hasInk && rightApp.hasInk)
                               ? (std::abs(leftApp.bgR - rightApp.bgR) + std::abs(leftApp.bgG - rightApp.bgG) +
                                  std::abs(leftApp.bgB - rightApp.bgB))
                               : 0;
        const int maxChStep = (leftApp.hasInk && rightApp.hasInk)
                                  ? std::max({std::abs(leftApp.bgR - rightApp.bgR),
                                              std::abs(leftApp.bgG - rightApp.bgG),
                                              std::abs(leftApp.bgB - rightApp.bgB)})
                                  : 0;
        const int inkDiffLR = (leftApp.hasInk && rightApp.hasInk)
                                  ? (std::abs(leftApp.inkR - rightApp.inkR) + std::abs(leftApp.inkG - rightApp.inkG) +
                                     std::abs(leftApp.inkB - rightApp.inkB))
                                  : 0;
        const int bgLumA = lumOf(leftApp.bgR, leftApp.bgG, leftApp.bgB);
        const int bgLumB = lumOf(rightApp.bgR, rightApp.bgG, rightApp.bgB);
        const int polA = bgLumA - lumOf(leftApp.inkR, leftApp.inkG, leftApp.inkB);
        const int polB = bgLumB - lumOf(rightApp.inkR, rightApp.inkG, rightApp.inkB);
        const bool samePolarityNeutral =
            leftApp.hasInk && rightApp.hasInk && ((polA >= 40 && polB >= 40) || (polA <= -40 && polB <= -40)) &&
            chromaOf(leftApp.inkR, leftApp.inkG, leftApp.inkB) <= 45 &&
            chromaOf(rightApp.inkR, rightApp.inkG, rightApp.inkB) <= 45;
        // Neutral inline code/highlight pills inside running prose only shift background luminance
        // mildly compared to colored UI badges or dark/light buttons, and keep matching ink polarity.
        const bool neutralInlineHighlight =
            samePolarityNeutral && chromaOf(leftApp.bgR, leftApp.bgG, leftApp.bgB) <= 24 &&
            chromaOf(rightApp.bgR, rightApp.bgG, rightApp.bgB) <= 24 && bgStep <= 45 && maxChStep <= 20;
        // Subtle faceted dark game dialogs (e.g. geometric blue polygons) shift background modestly
        // across one continuous sentence while keeping identical bright ink on dark surfaces.
        const int inkChromaDiff =
            (leftApp.hasInk && rightApp.hasInk)
                ? std::abs(chromaOf(leftApp.inkR, leftApp.inkG, leftApp.inkB) -
                           chromaOf(rightApp.inkR, rightApp.inkG, rightApp.inkB))
                : 0;
        const bool darkFacetedDialog =
            leftApp.hasInk && rightApp.hasInk && bgLumA <= 95 && bgLumB <= 95 &&
            polA <= -80 && polB <= -80 && inkDiffLR <= 56 && inkChromaDiff <= 36 && bgStep <= 54 &&
            maxChStep <= 36;
        // Across bokeh/photos or JPEG-quantized colored bubbles, adjacent words separated by a
        // normal word space can show bgStep >= 18 even with matching ink & polarity and zero crisp
        // card/badge border in the exterior strip across the seam. When a merged group's narrow
        // edge fragment sits directly over a bokeh highlight, also consult the group-wide
        // appearance so identical-hue words stay joined.
        bool smoothBackdropJoin = false;
        const auto& grpLeftApp = aFirst ? ga.app : gb.app;
        const auto& grpRightApp = aFirst ? gb.app : ga.app;
        int bestInkDiff = inkDiffLR;
        int bestInkChrDiff = inkChromaDiff;
        int bestPolA = polA;
        int bestPolB = polB;
        if (grpLeftApp.hasInk && grpRightApp.hasInk) {
            const int gPolA =
                lumOf(grpLeftApp.bgR, grpLeftApp.bgG, grpLeftApp.bgB) -
                lumOf(grpLeftApp.inkR, grpLeftApp.inkG, grpLeftApp.inkB);
            const int gPolB =
                lumOf(grpRightApp.bgR, grpRightApp.bgG, grpRightApp.bgB) -
                lumOf(grpRightApp.inkR, grpRightApp.inkG, grpRightApp.inkB);
            const int gInkDiff = std::abs(grpLeftApp.inkR - grpRightApp.inkR) +
                                 std::abs(grpLeftApp.inkG - grpRightApp.inkG) +
                                 std::abs(grpLeftApp.inkB - grpRightApp.inkB);
            const int gChrDiff = std::abs(chromaOf(grpLeftApp.inkR, grpLeftApp.inkG, grpLeftApp.inkB) -
                                          chromaOf(grpRightApp.inkR, grpRightApp.inkG, grpRightApp.inkB));
            if (((gPolA >= 28 && gPolB >= 28) || (gPolA <= -28 && gPolB <= -28)) &&
                gInkDiff < bestInkDiff) {
                bestInkDiff = gInkDiff;
                bestInkChrDiff = gChrDiff;
                bestPolA = gPolA;
                bestPolB = gPolB;
            }
        }
        if (!neutralInlineHighlight && !darkFacetedDialog && leftApp.hasInk && rightApp.hasInk &&
            ((bestPolA >= 28 && bestPolB >= 28) || (bestPolA <= -28 && bestPolB <= -28)) &&
            ((bestInkDiff <= 90 && bestInkChrDiff <= 55) || (bestInkDiff <= 115 && bestInkChrDiff <= 38)) &&
            gap >= -std::max<LONG>(4, refH / 4) &&
            gap <= std::max<LONG>(14, LONG(std::lround(maxH * 1.15f)))) {
            const LONG sX0 = std::max<LONG>(0, leftRect.right - 3);
            const LONG sX1 = std::min<LONG>(image.width - 1, rightRect.left + 3);
            const LONG sTop = std::min(leftRect.top, rightRect.top);
            const LONG sBot = std::max(leftRect.bottom, rightRect.bottom);
            auto stripMaxAdjStep = [&](LONG y0, LONG y1) -> int {
                if (y1 <= y0 || sX1 - sX0 < 2)
                    return 999;
                int maxStep = 0;
                int pR = -1, pG = -1, pB = -1;
                for (LONG x = sX0; x <= sX1; ++x) {
                    int sr = 0, sg = 0, sb = 0, cnt = 0;
                    for (LONG y = y0; y < y1; ++y) {
                        const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                        sr += p[2];
                        sg += p[1];
                        sb += p[0];
                        ++cnt;
                    }
                    if (cnt > 0) {
                        const int cr = sr / cnt, cg = sg / cnt, cb = sb / cnt;
                        if (pR >= 0)
                            maxStep = std::max(maxStep, std::abs(cr - pR) + std::abs(cg - pG) + std::abs(cb - pB));
                        pR = cr;
                        pG = cg;
                        pB = cb;
                    }
                }
                return maxStep;
            };
            const int topAdj = stripMaxAdjStep(std::max<LONG>(0, sTop - 3), sTop);
            const int botAdj = stripMaxAdjStep(sBot, std::min<LONG>(image.height, sBot + 3));
            const int bestAdj = std::min(topAdj, botAdj);
            const bool strongPol = (bestPolA >= 35 && bestPolB >= 35) || (bestPolA <= -35 && bestPolB <= -35);
            if ((strongPol && bestInkDiff <= 90 && bestInkChrDiff <= 55 && bestAdj <= 26) ||
                (bestInkChrDiff <= 38 && bestAdj <= 22))
                smoothBackdropJoin = true;
        }
        // Highlighted prose continuation (e.g. text-selection box starting mid-sentence): identical
        // ink color and polarity across a normal single word space between lowercase words.
        const bool proseSelectionContinue =
            leftApp.hasInk && rightApp.hasInk && inkDiffLR <= 60 && inkChromaDiff <= 36 &&
            ((polA >= 55 && polB >= 55) || (polA <= -55 && polB <= -55)) &&
            gap >= 0 && gap <= std::max<LONG>(10, LONG(std::lround(maxH * .45f))) &&
            leftEndsWord && rightStartsLower && hasAlpha(lTrim) && hasAlpha(rTrim) &&
            !hasDigit(rTrim) && !EndsSentence(lTrim);
        if (!neutralInlineHighlight && !darkFacetedDialog && !smoothBackdropJoin &&
            !proseSelectionContinue) {
            const bool gradientSurface =
                (!leftApp.hasInk || !rightApp.hasInk || bgStep >= 14) &&
                SharesGradientAcrossGap(image, leftRect, rightRect, leftApp, rightApp);
            if (!gradientSurface) {
                if (!AppearanceMatches(leftApp, rightApp))
                    return false;
                if (bgStep >= 18)
                    return false;
            }
        }
        RECT overlap{};
        const bool touching = IntersectRect(&overlap, &a, &b) && Height(overlap) >= .65f * minH &&
                              Width(overlap) < .5f * std::min(Width(a), Width(b)) && inkGap <= maxInkGap;
        bool adjacent = gap <= maxBoxGap && gap >= -std::max<LONG>(4, refH / 4) && inkGap <= maxInkGap;
        if (!adjacent && !touching && gap > maxBoxGap &&
            gap <= std::max<LONG>(16, LONG(std::lround(maxH * 1.75f)))) {
            bool skippedMiddle = false;
            for (const auto& mid : groups) {
                if (&mid == &ga || &mid == &gb)
                    continue;
                const LONG midV = std::min(mid.rect.bottom, std::max(leftRect.bottom, rightRect.bottom)) -
                                  std::max(mid.rect.top, std::min(leftRect.top, rightRect.top));
                if (midV >= minH / 2 && mid.rect.right > leftRect.right && mid.rect.left < rightRect.left) {
                    skippedMiddle = true;
                    break;
                }
            }
            if (!skippedMiddle) {
                const LONG vTop = std::max(leftRect.top, rightRect.top);
                const LONG vBot = std::min(leftRect.bottom, rightRect.bottom);
                const LONG blankSpan =
                    MaxBlankSpanInGap(image, leftInk.second, rightInk.first, vTop, vBot, leftApp, rightApp);
                if (blankSpan <= maxBoxGap ||
                    SharesEnclosedPillAcrossGap(image, leftRect, rightRect, leftApp, rightApp))
                    adjacent = true;
            }
        }
        if (!touching && !adjacent)
            return false;
        // Never bridge across a multi-row vertical column gutter in multi-column newspapers,
        // academic papers, or borderless tables: require multiple vertically neighboring rows to
        // terminate on the left and begin on the right of this exact gap, backed by an unbroken
        // multi-line ink-free background river directly above or below.
        if (gap >= std::max<LONG>(6, LONG(std::lround(refH * .48f))) &&
            leftApp.hasInk && rightApp.hasInk && bgStep <= 45) {
            const LONG sTop = std::min(leftRect.top, rightRect.top);
            const LONG sBot = std::max(leftRect.bottom, rightRect.bottom);
            const LONG nbrSpan = std::max<LONG>(48, refH * 6);
            int leftEndAbove = 0, leftEndBelow = 0, rightStartAbove = 0, rightStartBelow = 0;
            bool spanCrossesAbove = false, spanCrossesBelow = false;
            const LONG riverSpan = std::max<LONG>(24, LONG(std::lround(refH * 2.5f)));
            const LONG abY0 = std::max<LONG>(0, sTop - riverSpan);
            const LONG blY1 = std::min<LONG>(image.height, sBot + riverSpan);
            for (const auto& other : groups) {
                if (&other == &ga || &other == &gb)
                    continue;
                const RECT& r = other.rect;
                if (r.bottom <= sTop - nbrSpan || r.top >= sBot + nbrSpan)
                    continue;
                const bool isAbove = r.bottom <= sTop + 2;
                const bool isBelow = r.top >= sBot - 2;
                if (!isAbove && !isBelow)
                    continue;
                const bool crossesGutter = r.left < leftRect.right - 2 && r.right > rightRect.left + 2;
                if (crossesGutter) {
                    if (isAbove && r.bottom > abY0)
                        spanCrossesAbove = true;
                    if (isBelow && r.top < blY1)
                        spanCrossesBelow = true;
                }
                if (r.right <= rightRect.left + 2 && r.right >= leftRect.right - std::max<LONG>(8, refH)) {
                    if (isAbove)
                        ++leftEndAbove;
                    else
                        ++leftEndBelow;
                }
                if (r.left >= leftRect.right - 2 && r.left <= rightRect.left + std::max<LONG>(8, refH)) {
                    if (isAbove)
                        ++rightStartAbove;
                    else
                        ++rightStartBelow;
                }
            }
            const bool alignedColGutter =
                (leftEndAbove + leftEndBelow >= 2) && (rightStartAbove + rightStartBelow >= 2) &&
                ((leftEndAbove >= 1 && rightStartAbove >= 1) || (leftEndBelow >= 1 && rightStartBelow >= 1));
            if (alignedColGutter) {
                const int bgR = (leftApp.bgR + rightApp.bgR) / 2;
                const int bgG = (leftApp.bgG + rightApp.bgG) / 2;
                const int bgB = (leftApp.bgB + rightApp.bgB) / 2;
                const LONG gx0 = std::max<LONG>(0, leftRect.right + 1);
                const LONG gx1 = std::min<LONG>(image.width, rightRect.left);
                auto hasCleanRiver = [&](LONG y0, LONG y1) -> bool {
                    const LONG hBand = y1 - y0;
                    if (hBand < std::max<LONG>(20, refH * 2) || gx1 - gx0 < 5)
                        return false;
                    const int maxDirtyRows = std::max(1, int(hBand / 50));
                    int curCleanCols = 0, bestCleanCols = 0;
                    for (LONG x = gx0; x < gx1; ++x) {
                        int dirty = 0;
                        for (LONG y = y0; y < y1; ++y) {
                            const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                            if (std::abs(int(p[2]) - bgR) + std::abs(int(p[1]) - bgG) +
                                    std::abs(int(p[0]) - bgB) >
                                54) {
                                if (++dirty > maxDirtyRows)
                                    break;
                            }
                        }
                        if (dirty <= maxDirtyRows) {
                            ++curCleanCols;
                            bestCleanCols = std::max(bestCleanCols, curCleanCols);
                        } else {
                            curCleanCols = 0;
                        }
                    }
                    return bestCleanCols >= 5;
                };
                if ((!spanCrossesAbove && leftEndAbove >= 1 && rightStartAbove >= 1 &&
                     hasCleanRiver(abY0, sTop)) ||
                    (!spanCrossesBelow && leftEndBelow >= 1 && rightStartBelow >= 1 &&
                     hasCleanRiver(sBot, blY1)))
                    return false;
            }
        }
        if (HasVerticalSeparator(image, leftRect, rightRect, leftInk.second, rightInk.first,
                                 neutralInlineHighlight || cjkBracketJoin || darkFacetedDialog ||
                                     proseSelectionContinue,
                                 proseSelectionContinue))
            return false;
        // Do not let an L-shaped tall/short pair's UnionRect swallow an independent sub-line caption
        // sitting in the empty corner above or below the shorter fragment.
        RECT joined{};
        UnionRect(&joined, &a, &b);
        for (const auto& other : groups) {
            if (&other == &ga || &other == &gb)
                continue;
            RECT inter{};
            if (!IntersectRect(&inter, &joined, &other.rect))
                continue;
            const long long interArea = 1LL * Width(inter) * Height(inter);
            const long long otherArea = 1LL * Width(other.rect) * Height(other.rect);
            if (otherArea > 0 && interArea * 10 >= otherArea * 4) {
                RECT ovA{}, ovB{};
                const bool touchesOrig = IntersectRect(&ovA, &a, &other.rect) || IntersectRect(&ovB, &b, &other.rect);
                if (!touchesOrig)
                    return false;
            }
        }
        outGap = std::max<LONG>(0, gap);
        return true;
    };
    for (;;) {
        size_t bestI = groups.size(), bestJ = groups.size();
        LONG bestGap = LONG_MAX;
        for (size_t i = 0; i < groups.size(); ++i) {
            for (size_t j = i + 1; j < groups.size(); ++j) {
                LONG gap = 0;
                if (canMergeHorizontal(groups[i], groups[j], gap) && gap < bestGap) {
                    bestGap = gap;
                    bestI = i;
                    bestJ = j;
                }
            }
        }
        if (bestI >= groups.size())
            break;
        auto& dst = groups[bestI];
        auto& src = groups[bestJ];
        const bool dstWasLeftmost = dst.rect.left <= src.rect.left;
        const bool dstWasRightmost = dst.rect.right >= src.rect.right;
        dst.parts.insert(dst.parts.end(), std::make_move_iterator(src.parts.begin()),
                         std::make_move_iterator(src.parts.end()));
        // Keep merged parts sorted left-to-right during the fixed-point loop so `groupText`
        // preserves true leading/trailing words and CJK brackets on subsequent merges.
        std::stable_sort(dst.parts.begin(), dst.parts.end(),
                         [](const TextLine& a, const TextLine& b) { return a.rect.left < b.rect.left; });
        RECT merged{};
        UnionRect(&merged, &dst.rect, &src.rect);
        dst.rect = merged;
        dst.confidence = std::min(dst.confidence, src.confidence);
        dst.unread = dst.unread && src.unread;
        dst.inkSpan = {std::min(dst.inkSpan.first, src.inkSpan.first),
                       std::max(dst.inkSpan.second, src.inkSpan.second)};
        if (!dst.app.hasInk && src.app.hasInk)
            dst.app = src.app;
        if (!dstWasLeftmost && src.leftApp.hasInk)
            dst.leftApp = src.leftApp;
        if (!dstWasRightmost && src.rightApp.hasInk)
            dst.rightApp = src.rightApp;
        groups.erase(groups.begin() + bestJ);
    }
    lines.clear();
    lines.reserve(groups.size());
    for (auto& g : groups) {
        bool rtlLine = false;
        for (const auto& part : g.parts)
            if (HasRtlScript(part.text)) {
                rtlLine = true;
                break;
            }
        std::stable_sort(g.parts.begin(), g.parts.end(), [rtlLine](const TextLine& a, const TextLine& b) {
            return rtlLine ? a.rect.left > b.rect.left : a.rect.left < b.rect.left;
        });
        TextLine combined;
        combined.rect = g.rect;
        combined.confidence = g.confidence;
        if (g.parts.size() == 1)
            combined.obb = g.obb;
        for (size_t k = 0; k < g.parts.size(); ++k) {
            if (k > 0)
                combined.text += ' ';
            combined.text += g.parts[k].text;
        }
        lines.push_back(std::move(combined));
    }
    // Reading order follows the page shape. A page of vertical columns reads right to left, each
    // column top to bottom; a horizontal page reads top to bottom, left to right.
    const bool columnPage =
        std::count_if(lines.begin(), lines.end(),
                      [](const auto& line) { return Height(line.rect) > Width(line.rect); }) *
            2 >
        int(lines.size());
    if (columnPage)
        std::stable_sort(lines.begin(), lines.end(), [](const auto& a, const auto& b) {
            const int hOverlap = std::min(a.rect.right, b.rect.right) - std::max(a.rect.left, b.rect.left);
            const int vOverlap = std::min(a.rect.bottom, b.rect.bottom) - std::max(a.rect.top, b.rect.top);
            const bool sameColumn =
                hOverlap * 10 >= std::min(Width(a.rect), Width(b.rect)) * 4 &&
                vOverlap * 10 < std::min(Height(a.rect), Height(b.rect)) * 3;
            if (!sameColumn)
                return (a.rect.left + a.rect.right) > (b.rect.left + b.rect.right);
            return a.rect.top < b.rect.top;
        });
    else
        std::stable_sort(lines.begin(), lines.end(), [](const auto& a, const auto& b) {
            return a.rect.top == b.rect.top ? a.rect.left < b.rect.left : a.rect.top < b.rect.top;
        });
    std::vector<LineAppearance> appearances(lines.size());
    std::vector<TextHaloInfo> lineHalos(lines.size());
    for (size_t i = 0; i < lines.size(); ++i) {
        appearances[i] = MeasureLineAppearance(image, lines[i].rect);
        lineHalos[i] = AnalyzeLineHalo(image, lines[i].rect);
    }
    std::vector<CellTextProfile> lineProfiles;
    std::vector<LONG> maxBottomPrefix;
    std::vector<std::vector<size_t>> rowSiblingsCache;
    std::vector<unsigned char> rowSiblingsReady;
    if (!columnPage) {
        lineProfiles.resize(lines.size());
        maxBottomPrefix.resize(lines.size());
        rowSiblingsCache.resize(lines.size());
        rowSiblingsReady.assign(lines.size(), 0);
        for (size_t i = 0; i < lines.size(); ++i) {
            lineProfiles[i] = AnalyzeCellText(lines[i].text);
            maxBottomPrefix[i] =
                i == 0 ? lines[i].rect.bottom : std::max(maxBottomPrefix[i - 1], lines[i].rect.bottom);
        }
    }
    auto getRowSiblings = [&](size_t idx) -> const std::vector<size_t>& {
        if (rowSiblingsReady[idx])
            return rowSiblingsCache[idx];
        rowSiblingsReady[idx] = 1;
        auto& sibs = rowSiblingsCache[idx];
        const RECT& rowRect = lines[idx].rect;
        const int rowH = Height(rowRect);
        const float maxSibH = std::max(float(rowH) * 2.2f, float(rowH) + 10.f);
        auto tryAdd = [&](size_t cand) {
            const RECT& candRect = lines[cand].rect;
            const int candH = Height(candRect);
            if (candH <= 0 || float(candH) > maxSibH)
                return;
            const int vOv =
                int(std::min(rowRect.bottom, candRect.bottom) - std::max(rowRect.top, candRect.top));
            const int minH = std::min(rowH, candH);
            if (vOv * 100 < minH * 45)
                return;
            const LONG hGap = std::max(candRect.left - rowRect.right, rowRect.left - candRect.right);
            if (hGap < 0)
                return;
            sibs.push_back(cand);
        };
        for (size_t fwd = idx + 1; fwd < lines.size(); ++fwd) {
            if (lines[fwd].rect.top >= rowRect.bottom)
                break;
            tryAdd(fwd);
        }
        for (size_t rev = idx; rev > 0; --rev) {
            const size_t cand = rev - 1;
            if (maxBottomPrefix[cand] <= rowRect.top)
                break;
            tryAdd(cand);
        }
        return sibs;
    };
    std::vector<TextRegion> regions;
    std::vector<LineAppearance> regionAppearances;
    std::vector<TextHaloInfo> regionHalos;
    std::vector<std::vector<size_t>> regionLineIndices;
    auto areSeparateTableRows = [&](size_t rIdx, size_t lIdx, float refH) -> bool {
        if (allUnread)
            return false;
        const auto& rLineIndices = regionLineIndices[rIdx];
        const size_t lastIdx = rLineIndices.back();
        const auto& lastProf = lineProfiles[lastIdx];
        const auto& curProf = lineProfiles[lIdx];
        const RECT& lastRect = lines[lastIdx].rect;
        const RECT& curRect = lines[lIdx].rect;
        const bool bothNumeric =
            IsNumericTabularCell(lastProf, lastRect, refH) && IsNumericTabularCell(curProf, curRect, refH);
        if (!bothNumeric && (curProf.startsLowerAscii || lastProf.endsWordHyphen))
            return false;
        const bool bothShortTabular =
            bothNumeric ||
            (IsShortTabularValue(lastProf, lastRect, refH) && IsShortTabularValue(curProf, curRect, refH));
        const bool sameLeftEdge =
            std::abs(curRect.left - lastRect.left) <= std::max<LONG>(6, LONG(std::lround(refH * 0.40f)));
        const bool sameRightEdge =
            std::abs(curRect.right - lastRect.right) <= std::max<LONG>(6, LONG(std::lround(refH * 0.55f)));
        const bool lastEndsTerminal = EndsSentence(lines[lastIdx].text);
        if (!bothShortTabular && (sameLeftEdge || sameRightEdge)) {
            // Wide wrapped prose paragraphs (e.g. a 2-column academic paper with a prose column
            // beside a table in the other page column) must never be split line-by-line as table
            // rows, including first-line indented CJK paragraphs flush on the right margin.
            const bool wideCjkProse =
                float(Width(lastRect)) >= refH * 14.0f &&
                ((!lastEndsTerminal && float(Width(curRect)) >= refH * 2.0f &&
                  (lastProf.cjk >= 14 ||
                   (lastProf.cjk >= 8 && (lastProf.endsClausePunct || lastProf.hasInteriorSentenceEnd)))) ||
                 (sameLeftEdge && sameRightEdge && lastProf.cjk >= 14 && curProf.cjk >= 12 &&
                  float(Width(curRect)) >= refH * 12.0f));
            const bool widePunctProse =
                float(Width(lastRect)) >= refH * 14.0f && float(Width(curRect)) >= refH * 6.0f &&
                !lastEndsTerminal && (lastProf.endsClausePunct || lastProf.hasInteriorSentenceEnd);
            if (wideCjkProse || widePunctProse)
                return false;
        }
        const bool rtlPair = HasRtlScript(lines[lastIdx].text) || HasRtlScript(lines[lIdx].text);
        const bool wideNonRtlText =
            !rtlPair && !bothShortTabular && float(Width(lastRect)) >= refH * 14.0f &&
            float(Width(curRect)) >= refH * 8.0f && (sameLeftEdge || sameRightEdge);
        const float minHorizGap = std::max(2.f, refH * 0.4f);
        const LONG minVertSep = std::max<LONG>(4, LONG(std::lround(refH * 0.45f)));
        auto collectFilteredSibs = [&](size_t rowIdx, size_t excludeIdx, std::vector<size_t>& outSibs) {
            outSibs.clear();
            const RECT& baseRect = lines[rowIdx].rect;
            const auto& rawSibs = getRowSiblings(rowIdx);
            for (size_t s : rawSibs) {
                if (s == excludeIdx || IsUnreadText(lines[s].text))
                    continue;
                const RECT& sRect = lines[s].rect;
                const LONG hGap = std::max(sRect.left - baseRect.right, baseRect.left - sRect.right);
                if (float(hGap) < minHorizGap)
                    continue;
                // Do not treat cells across an intervening wide prose column as same-table siblings.
                const bool sOnRight = sRect.left >= baseRect.right;
                bool crossedProseCol = false;
                for (size_t m : rawSibs) {
                    if (m == s || m == excludeIdx || IsUnreadText(lines[m].text))
                        continue;
                    const RECT& mRect = lines[m].rect;
                    const bool between =
                        sOnRight ? (mRect.left >= baseRect.right && mRect.right <= sRect.left)
                                 : (mRect.left >= sRect.right && mRect.right <= baseRect.left);
                    if (!between)
                        continue;
                    const auto& mp = lineProfiles[m];
                    if (!IsCompactTableCell(mp, mRect, refH) && float(Width(mRect)) >= refH * 10.0f &&
                        (mp.letters >= 14 || mp.cjk >= 8)) {
                        crossedProseCol = true;
                        break;
                    }
                }
                if (!crossedProseCol)
                    outSibs.push_back(s);
            }
        };
        auto checkRowPair = [&](size_t rowAIdx, size_t rowBIdx, bool requireMultiNumeric,
                                bool allowSubheaderChecks) -> bool {
            std::vector<size_t> sibsA, sibsB;
            collectFilteredSibs(rowAIdx, rowBIdx, sibsA);
            collectFilteredSibs(rowBIdx, rowAIdx, sibsB);
            const RECT& rectA = lines[rowAIdx].rect;
            const RECT& rectB = lines[rowBIdx].rect;
            int numRightA = 0, numLeftA = 0;
            int numRightB = 0, numLeftB = 0;
            int compactCountA = 0, compactCountB = 0;
            int compactRightA = 0, compactRightB = 0;
            int pureNumRightA = 0, pureNumLeftA = 0;
            int pureNumRightB = 0, pureNumLeftB = 0;
            for (size_t s : sibsA) {
                const auto& sp = lineProfiles[s];
                const RECT& sr = lines[s].rect;
                const bool onRight = sr.left >= rectA.right;
                if (IsNumericTabularCell(sp, sr, refH)) {
                    if (onRight)
                        ++numRightA;
                    else
                        ++numLeftA;
                    if (sp.digits > 0 && sp.letters == 0 && sp.cjk == 0) {
                        if (onRight)
                            ++pureNumRightA;
                        else
                            ++pureNumLeftA;
                    }
                }
                if (IsCompactTableCell(sp, sr, refH)) {
                    ++compactCountA;
                    if (onRight)
                        ++compactRightA;
                }
            }
            for (size_t s : sibsB) {
                const auto& sp = lineProfiles[s];
                const RECT& sr = lines[s].rect;
                const bool onRight = sr.left >= rectB.right;
                if (IsNumericTabularCell(sp, sr, refH)) {
                    if (onRight)
                        ++numRightB;
                    else
                        ++numLeftB;
                    if (sp.digits > 0 && sp.letters == 0 && sp.cjk == 0) {
                        if (onRight)
                            ++pureNumRightB;
                        else
                            ++pureNumLeftB;
                    }
                }
                if (IsCompactTableCell(sp, sr, refH)) {
                    ++compactCountB;
                    if (onRight)
                        ++compactRightB;
                }
            }
            const int numCountA = numRightA + numLeftA;
            const int numCountB = numRightB + numLeftB;
            if (wideNonRtlText && numRightA == 0 && numRightB == 0 && compactRightA == 0 &&
                compactRightB == 0 &&
                (numLeftA >= 2 || numLeftB >= 2 || (compactCountA >= 2 && compactCountB >= 2))) {
                return false;
            }
            if (allowSubheaderChecks) {
                // Table section subheader transitions: a label ending with ':'/'：' never merges with
                // a numeric data row, and a narrower header row with zero siblings above a wider
                // multi-column numeric data row starts a new row rather than wrapping.
                if (numCountA >= 2 && sibsB.empty() && lineProfiles[rowBIdx].endsColon)
                    return true;
                if (sibsA.empty() && lineProfiles[rowAIdx].endsColon && numCountB >= 1)
                    return true;
                if (sibsA.empty() && numCountB >= 2 && float(Width(rectA)) < float(Width(rectB)) * 0.88f)
                    return true;
            }
            if (sibsA.empty() || sibsB.empty())
                return false;
            int alignedAnyPairs = 0;
            int alignedNumericPairs = 0;
            int alignedTabularPairs = 0;
            int alignedCompactPairs = 0;
            bool sparseSameSidePureNumeric = false;
            for (size_t aIdx : sibsA) {
                const RECT& ra = lines[aIdx].rect;
                const auto& pa = lineProfiles[aIdx];
                const bool aOnRight = ra.left >= rectA.right;
                const LONG cA = (ra.top + ra.bottom) / 2;
                const bool aNumeric = IsNumericTabularCell(pa, ra, refH);
                const bool aPureNum = aNumeric && pa.digits > 0 && pa.letters == 0 && pa.cjk == 0;
                const bool aTabular = IsShortTabularValue(pa, ra, refH);
                const bool aCompact = IsCompactTableCell(pa, ra, refH);
                for (size_t bIdx : sibsB) {
                    if (aIdx == bIdx)
                        continue;
                    const RECT& rb = lines[bIdx].rect;
                    const bool bOnRight = rb.left >= rectB.right;
                    if (aOnRight != bOnRight)
                        continue;
                    const LONG cB = (rb.top + rb.bottom) / 2;
                    if (rb.top <= ra.top || cB - cA < minVertSep)
                        continue;
                    const int sibVOv =
                        int(std::min(ra.bottom, rb.bottom) - std::max(ra.top, rb.top));
                    if (sibVOv * 2 >= std::min(Height(ra), Height(rb)))
                        continue;
                    const auto& pb = lineProfiles[bIdx];
                    const bool bNumeric = IsNumericTabularCell(pb, rb, refH);
                    const bool bPureNum = bNumeric && pb.digits > 0 && pb.letters == 0 && pb.cjk == 0;
                    if (aPureNum && bPureNum) {
                        const bool multiEachSide =
                            aOnRight ? (pureNumRightA >= 2 && pureNumRightB >= 2)
                                     : (pureNumLeftA >= 2 && pureNumLeftB >= 2);
                        if (multiEachSide)
                            sparseSameSidePureNumeric = true;
                    }
                    const int xOv = int(std::min(ra.right, rb.right) - std::max(ra.left, rb.left));
                    const int minW = std::min(Width(ra), Width(rb));
                    if (minW <= 0 || xOv * 100 < minW * 35)
                        continue;
                    ++alignedAnyPairs;
                    if (aNumeric && bNumeric)
                        ++alignedNumericPairs;
                    const bool bTabular = IsShortTabularValue(pb, rb, refH);
                    if (aTabular && bTabular)
                        ++alignedTabularPairs;
                    const bool bCompact = IsCompactTableCell(pb, rb, refH);
                    if (aCompact && bCompact)
                        ++alignedCompactPairs;
                }
            }
            if (requireMultiNumeric)
                return sibsA.size() >= 2 && sibsB.size() >= 2 && alignedNumericPairs >= 2;
            if (bothShortTabular && alignedAnyPairs >= 1)
                return true;
            if (alignedTabularPairs >= 1)
                return true;
            if (compactCountA >= 2 && compactCountB >= 2 && alignedCompactPairs >= 1)
                return true;
            if (sparseSameSidePureNumeric)
                return true;
            return false;
        };
        if (checkRowPair(lastIdx, lIdx, false, true))
            return true;
        if (rLineIndices.size() >= 2 && checkRowPair(rLineIndices.front(), lIdx, true, false))
            return true;
        return false;
    };
    for (size_t lineIndex = 0; lineIndex < lines.size(); ++lineIndex) {
        const auto& line = lines[lineIndex];
        const auto& lineApp = appearances[lineIndex];
        const bool lineUnread = IsUnreadText(line.text);
        size_t bestIndex = regions.size();
        int bestGap = INT_MAX;
        // A decorated line starts a new passage; it never continues the block above it.
        const bool opensPassage = StartsPassage(line.text);
        for (size_t regionIndex = 0; regionIndex < regions.size(); ++regionIndex) {
            auto& region = regions[regionIndex];
            if (opensPassage)
                continue;
            const bool regionUnread = IsUnreadText(region.text);
            if (lineUnread != regionUnread || (!allUnread && lineUnread))
                continue;
            const auto last = region.lines.back();
            const int gap = line.rect.top - last.bottom;
            const float h = region.lineHeight;
            const int overlap = std::min(last.right, line.rect.right) - std::max(last.left, line.rect.left);
            const bool verticalPair =
                columnPage && Width(last) > 0 && Height(last) * 5 > Width(last) * 6 &&
                Width(line.rect) > 0 && Height(line.rect) * 5 > Width(line.rect) * 6;
            if (verticalPair) {
                // Two tall vertical strips only stack into one column when separated by less than a single
                // glyph width (split column), never across a stacked speech-bubble neck or boundary.
                const float colW = float(std::min(Width(last), Width(line.rect)));
                const float maxColW = float(std::max(Width(last), Width(line.rect)));
                const LONG cLast = (last.left + last.right) / 2;
                const LONG cLine = (line.rect.left + line.rect.right) / 2;
                if (gap < -colW * .35f || gap > colW * .85f || gap >= bestGap ||
                    maxColW > colW * 1.50f || std::abs(cLast - cLine) > colW * .45f ||
                    overlap < colW * .55f || !AppearanceMatches(regionAppearances[regionIndex], lineApp))
                    continue;
            } else {
                const bool sentenceEnded = EndsSentence(region.text);
                // A short lowercase-only trailing word (e.g. "seams.", "servers.", "inversion.") lacks
                // ascenders, so its tight box is shorter and its top drops by the missing ascender height.
                auto startsLowercaseLatin = [](std::string_view s) {
                    size_t p = 0;
                    while (p < s.size() && (s[p] == ' ' || s[p] == '\t'))
                        ++p;
                    return p < s.size() && static_cast<unsigned char>(s[p]) >= 'a' &&
                           static_cast<unsigned char>(s[p]) <= 'z';
                };
                const bool sameLeftEdge =
                    std::abs(line.rect.left - last.left) <= std::max<LONG>(6, LONG(std::lround(h * .35f)));
                // Japanese/Chinese paragraphs indent line 1 by ~1 em (or ~0.45 em when line 2
                // begins with an opening bracket '「') while matching the paragraph column below.
                const bool indentedFirstLineWrap =
                    !columnPage && region.lines.size() == 1 && !sentenceEnded &&
                    (last.left - line.rect.left) >= LONG(std::lround(h * .35f)) &&
                    (last.left - line.rect.left) <= LONG(std::lround(h * 1.65f)) &&
                    Width(last) >= h * 8.f &&
                    ((std::abs(last.right - line.rect.right) <= LONG(std::lround(h * 1.5f)) &&
                      Width(line.rect) >= h * 8.f) ||
                     (EndsSentence(line.text) && line.rect.right <= last.right + LONG(std::lround(h)) &&
                      Width(line.rect) >= h * 4.f));
                const bool trailingLowercaseWrap =
                    !columnPage && !sentenceEnded && sameLeftEdge &&
                    Width(last) >= Width(line.rect) * 1.15f &&
                    startsLowercaseLatin(line.text) &&
                    Height(line.rect) >= h * .42f && Height(line.rect) <= h * 1.25f &&
                    (line.rect.bottom - last.bottom) <= h * 2.05f;
                const bool tightLeftContinuation =
                    !columnPage && !sentenceEnded && (sameLeftEdge || indentedFirstLineWrap) &&
                    Width(last) >= Width(line.rect) * .72f;
                float existingGapMax = 0.f;
                if (region.lines.size() >= 2) {
                    const auto& prevLine = region.lines[region.lines.size() - 2];
                    const float prevGap = float(last.top - prevLine.bottom);
                    if (prevGap > 0.f && prevGap <= h * 1.10f)
                        existingGapMax = prevGap * 1.15f + 2.f;
                }
                const float maxGap =
                    columnPage ? h * .9f
                               : (indentedFirstLineWrap
                                      ? h * .90f
                                      : (tightLeftContinuation
                                             ? std::max(h <= 16.f ? h * .84f : h * .78f,
                                                        std::min(h * .95f, existingGapMax))
                                             : h * .55f));
                const float minRatio =
                    columnPage ? .65f : (trailingLowercaseWrap ? .42f : (sentenceEnded ? .80f : .55f));
                const float maxRatio = columnPage ? 1.45f : (tightLeftContinuation ? 1.45f : 1.24f);
                const float ascenderSlack =
                    trailingLowercaseWrap ? std::max(0.f, h - float(Height(line.rect))) * .85f : 0.f;
                const float effectiveGap = float(gap) - ascenderSlack;
                if (gap < -h * .25f || effectiveGap > maxGap || gap >= bestGap || Height(line.rect) < h * minRatio ||
                    Height(line.rect) > h * maxRatio)
                    continue;
                const LONG centerLast = (last.left + last.right) / 2;
                const LONG centerLine = (line.rect.left + line.rect.right) / 2;
                const bool centerAligned =
                    std::abs(centerLast - centerLine) <= std::max<LONG>(6, LONG(std::lround(h * .75f)));
                const bool alignedHorizontally =
                    std::abs(line.rect.left - last.left) <= h * 2 ||
                    std::abs(line.rect.right - last.right) <= h || centerAligned;
                if (!alignedHorizontally ||
                    overlap < (centerAligned ? .50f : .65f) * std::min(Width(last), Width(line.rect)))
                    continue;
                if (!columnPage) {
                    const bool matchingHalo =
                        regionHalos[regionIndex].kind != TextHaloKind::None &&
                        regionHalos[regionIndex].kind == lineHalos[lineIndex].kind;
                    bool appOk = matchingHalo || AppearanceMatches(regionAppearances[regionIndex], lineApp);
                    if (!appOk && trailingLowercaseWrap) {
                        // On horizontal gradients, a wide full line's average backdrop differs from a
                        // short left-aligned trailing word's backdrop; compare the shared left slice.
                        const LONG sharedW = std::min(Width(last), Width(line.rect));
                        const RECT sliceLast{last.left, last.top, last.left + sharedW, last.bottom};
                        const LineAppearance localLast = MeasureLineAppearance(image, sliceLast);
                        appOk = AppearanceMatches(localLast, lineApp);
                    }
                    if (!appOk)
                        continue;
                    const bool rtlRegion = HasRtlScript(region.text) || HasRtlScript(line.text);
                    // An indented next line or a short preceding heading marks a paragraph boundary, unless
                    // the lines are center-aligned inside the same speech bubble or centered caption.
                    if (!centerAligned &&
                        (rtlRegion ? (last.right - line.rect.right > h * 1.1f ||
                                      (region.lines.size() >= 2 && line.rect.right - last.right > h * 1.1f))
                                   : (line.rect.left - last.left > h * 1.1f ||
                                      (region.lines.size() >= 2 && last.left - line.rect.left > h * 1.1f))))
                        continue;
                    if (Width(line.rect) > h * 4 && Width(last) < Width(line.rect) * .72f &&
                        (!centerAligned || sentenceEnded || gap > h * .45f))
                        continue;
                    // A substantially shorter trailing line in a multi-line region marks paragraph end,
                    // except when the preceding line did not end a sentence and the next line is a
                    // left-aligned lowercase word-wrap continuation (e.g. a long last word pushed down
                    // or a slightly ragged mid-paragraph wrap ending in "the" / "of").
                    const bool midParaLowerWrap =
                        !sentenceEnded && sameLeftEdge && startsLowercaseLatin(line.text) &&
                        gap <= std::max(6, int(h * .55f));
                    if (region.lines.size() >= 2 && !centerAligned && !trailingLowercaseWrap &&
                        !midParaLowerWrap &&
                        (rtlRegion ? (last.left > region.rect.left + LONG(h * 1.2f))
                                   : (last.right < region.rect.right - LONG(h * 1.2f))))
                        continue;
                    // A sentence-ending line that stops noticeably short of the paragraph width ends the block;
                    // a completed single-sentence description above a short non-sentence UI label also ends it.
                    if (sentenceEnded &&
                        (StartsListMarker(line.text) ||
                         Width(last) < std::max(Width(region.rect), Width(line.rect)) * .88f ||
                         (region.lines.size() == 1 && !EndsSentence(line.text) &&
                          Width(line.rect) < Width(last) * .75f && gap >= h * .28f)))
                        continue;
                    // Short stacked UI labels/menu items with noticeable vertical spacing remain separate.
                    if (Width(last) < h * 5.5f && Width(line.rect) < h * 5.5f && gap > h * .32f)
                        continue;
                    if (areSeparateTableRows(regionIndex, lineIndex, h))
                        continue;
                    if (region.lines.size() >= 2) {
                        std::vector<int> intraGaps;
                        std::vector<int> intraPitches;
                        intraGaps.reserve(region.lines.size() - 1);
                        intraPitches.reserve(region.lines.size() - 1);
                        for (size_t k = 1; k < region.lines.size(); ++k) {
                            intraGaps.push_back(std::max(0, int(region.lines[k].top - region.lines[k - 1].bottom)));
                            intraPitches.push_back(std::max(1, int(region.lines[k].bottom - region.lines[k - 1].bottom)));
                        }
                        std::sort(intraGaps.begin(), intraGaps.end());
                        std::sort(intraPitches.begin(), intraPitches.end());
                        const int medianIntra = intraGaps[intraGaps.size() / 2];
                        const int medianPitch = intraPitches[intraPitches.size() / 2];
                        const int curPitch = int(line.rect.bottom - last.bottom);
                        const bool pitchMatches =
                            trailingLowercaseWrap && curPitch > 0 &&
                            float(curPitch) <= float(medianPitch) * 1.38f + 3.f;
                        if (!pitchMatches && effectiveGap > std::max(h * .45f, float(medianIntra) * 1.45f + 2.f))
                            continue;
                    }
                }
            }
            if (region.text.size() + line.text.size() + 1 > 8192 || HasSeparator(image, last, line.rect))
                continue;
            RECT joined{};
            UnionRect(&joined, &region.rect, &line.rect);
            bool crosses = false;
            for (const auto& other : lines) {
                if (&other == &line || std::any_of(region.lines.begin(), region.lines.end(),
                                                   [&](RECT r) { return EqualRect(&r, &other.rect); }))
                    continue;
                RECT intersection{};
                if (IntersectRect(&intersection, &joined, &other.rect) &&
                    Height(intersection) > std::min(Height(other.rect), Height(line.rect)) * .25f) {
                    crosses = true;
                    break;
                }
            }
            if (crosses)
                continue;
            bestIndex = regionIndex;
            bestGap = gap;
        }
        if (bestIndex == regions.size()) {
            regions.push_back({0, line.rect, line.text, {line.rect}, float(Height(line.rect)), {},
                               line.confidence, line.obb});
            regionAppearances.push_back(lineApp);
            regionHalos.push_back(lineHalos[lineIndex]);
            regionLineIndices.push_back({lineIndex});
            continue;
        }
        auto* best = &regions[bestIndex];
        best->obb = {};
        if (lineApp.hasInk)
            regionAppearances[bestIndex] = lineApp;
        if (regionHalos[bestIndex].kind == TextHaloKind::None && lineHalos[lineIndex].kind != TextHaloKind::None)
            regionHalos[bestIndex] = lineHalos[lineIndex];
        best->confidence = std::min(best->confidence, line.confidence);
        best->text += '\n';
        best->text += line.text;
        best->lines.push_back(line.rect);
        regionLineIndices[bestIndex].push_back(lineIndex);
        RECT merged{};
        UnionRect(&merged, &best->rect, &line.rect);
        best->rect = merged;
        std::vector<int> heights;
        for (auto r : best->lines)
            heights.push_back(Height(r));
        std::sort(heights.begin(), heights.end());
        best->lineHeight = float(heights[heights.size() / 2]);
    }
    // One balloon wraps its sentence across neighbouring strips, and a strip on its own carries only a
    // fragment. Joining the strips of one balloon is what lets the translation read as one spoken line
    // instead of a row of separate words. Every strip rectangle survives in the region, so the glyph
    // size stays measurable from a single strip width.
    if (columnPage) {
        const auto isTallStrip = [](RECT line) {
            return Width(line) > 0 && Height(line) * 5 > Width(line) * 6;
        };
        const auto strips = [&](const TextRegion& region) {
            if (region.lines.empty())
                return false;
            size_t tall = 0;
            for (RECT line : region.lines)
                tall += isTallStrip(line) ? 1 : 0;
            return tall >= 1 && tall * 2 >= region.lines.size();
        };
        const auto isColumnTail = [&](const TextRegion& region, float stripW) {
            if (strips(region))
                return true;
            if (region.lines.size() != 1)
                return false;
            const RECT line = region.lines.front();
            return Width(line) >= stripW * .55f && Width(line) <= stripW * 1.45f &&
                   Height(line) * 2 >= Width(line) && Height(line) <= stripW * 2.5f;
        };
        const auto hasPanelBorderBetween = [&](RECT leftRect, RECT rightRect) -> bool {
            const LONG startX = std::max<LONG>(1, leftRect.right);
            const LONG endX = std::min<LONG>(image.width - 2, rightRect.left - 1);
            if (endX < startX)
                return false;
            const LONG topY = std::max<LONG>(0, std::min(leftRect.top, rightRect.top));
            const LONG botY = std::min<LONG>(image.height, std::max(leftRect.bottom, rightRect.bottom));
            const LONG extTop0 = std::max<LONG>(0, topY - 22);
            const LONG extBot1 = std::min<LONG>(image.height, botY + 22);
            if (topY - extTop0 < 12 && extBot1 - botY < 12)
                return false;
            auto isEdge = [&](LONG x, LONG y) {
                const auto p = (size_t(y) * image.width + x) * 4;
                int dL = 0, dR = 0;
                for (int c = 0; c < 3; ++c) {
                    dL += std::abs(int(image.bgra[p + c]) - int(image.bgra[p - 4 + c]));
                    dR += std::abs(int(image.bgra[p + c]) - int(image.bgra[p + 4 + c]));
                }
                return std::max(dL, dR) >= 48;
            };
            const LONG ovTop = std::max<LONG>(0, std::max(leftRect.top, rightRect.top));
            const LONG ovBot = std::min<LONG>(image.height, std::min(leftRect.bottom, rightRect.bottom));
            const LONG ovSpan = ovBot - ovTop;
            if (ovSpan < 16)
                return false;
            for (LONG x = startX; x <= endX; ++x) {
                int inHits = 0, extTopHits = 0, extBotHits = 0;
                int minL = 255, maxL = 0;
                for (LONG y = ovTop; y < ovBot; ++y) {
                    if (isEdge(x, y))
                        ++inHits;
                    const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                    const int l = (int(p[2]) * 30 + int(p[1]) * 59 + int(p[0]) * 11) / 100;
                    minL = std::min(minL, l);
                    maxL = std::max(maxL, l);
                }
                if (inHits * 10 < ovSpan * 8 || maxL - minL > 38)
                    continue;
                for (LONG y = extTop0; y < topY; ++y)
                    if (isEdge(x, y))
                        ++extTopHits;
                for (LONG y = botY; y < extBot1; ++y)
                    if (isEdge(x, y))
                        ++extBotHits;
                const bool farAbove = (topY - extTop0 >= 12) && (extTopHits * 10 >= (topY - extTop0) * 7);
                const bool farBelow = (extBot1 - botY >= 12) && (extBotHits * 10 >= (extBot1 - botY) * 7);
                if (farAbove && farBelow)
                    return true;
            }
            return false;
        };
        const auto lumOf = [](int r, int g, int b) { return (r * 30 + g * 59 + b * 11) / 100; };
        std::vector<BubbleCheck> regionBubbles(regions.size());
        for (size_t i = 0; i < regions.size(); ++i)
            regionBubbles[i] = CheckBubbleEnclosure(image, regions[i].rect);
        for (size_t i = 0; i < regions.size(); ++i) {
            for (size_t j = i + 1; j < regions.size();) {
                auto& keep = regions[i];
                const auto& join = regions[j];
                RECT keepLeftCol = keep.lines.front();
                for (const RECT& ln : keep.lines)
                    if (ln.left < keepLeftCol.left)
                        keepLeftCol = ln;
                RECT joinRightCol = join.lines.front();
                for (const RECT& ln : join.lines)
                    if (ln.right > joinRightCol.right)
                        joinRightCol = ln;
                const float strip = float(std::max(1, Width(keepLeftCol)));
                const float joinStrip = float(std::max(1, Width(joinRightCol)));
                const LONG overlap =
                    std::min(keep.rect.bottom, join.rect.bottom) - std::max(keep.rect.top, join.rect.top);
                const LONG minH = std::min(Height(keep.rect), Height(join.rect));
                const LONG spacing = keepLeftCol.left - joinRightCol.right;
                const LONG topDiff = std::abs(keepLeftCol.top - joinRightCol.top);
                const LONG midDiff = std::abs(((keepLeftCol.top + keepLeftCol.bottom) -
                                               (joinRightCol.top + joinRightCol.bottom)) /
                                              2);
                const bool topAligned = topDiff <= std::max<LONG>(8, LONG(strip * .75f));
                const bool centerAligned = midDiff <= std::max<LONG>(10, LONG(strip * .90f));
                const int minOverlapPct = topAligned ? 35 : 45;
                const bool matchingTightHalo =
                    regionHalos[i].kind != TextHaloKind::None &&
                    regionHalos[i].kind == regionHalos[j].kind && topDiff <= 6 && spacing <= 6;
                const float maxStripRatio = matchingTightHalo ? 1.65f : 1.45f;
                if (!strips(keep) || !isColumnTail(join, strip) ||
                    joinStrip < strip * .55f || joinStrip > strip * maxStripRatio ||
                    spacing < -LONG(strip * .45f) || spacing > LONG(strip * .95f) ||
                    overlap * 100 <= minH * minOverlapPct ||
                    hasPanelBorderBetween(joinRightCol, keepLeftCol)) {
                    ++j;
                    continue;
                }
                const auto& hKeep = regionHalos[i];
                const auto& hJoin = regionHalos[j];
                const auto& bKeep = regionBubbles[i];
                const auto& bJoin = regionBubbles[j];
                const auto& aKeep = regionAppearances[i];
                const auto& aJoin = regionAppearances[j];
                bool canMerge = false;
                const bool keepIsHaloFloating =
                    hKeep.kind != TextHaloKind::None && (hKeep.complexBackground || hKeep.halftoneBackground);
                const bool joinIsHaloFloating =
                    hJoin.kind != TextHaloKind::None && (hJoin.complexBackground || hJoin.halftoneBackground);
                const bool bothStrictBubble =
                    bKeep.strict && bJoin.strict && !keepIsHaloFloating && !joinIsHaloFloating;
                const bool anyHalo =
                    hKeep.kind != TextHaloKind::None || hJoin.kind != TextHaloKind::None;
                if (!bothStrictBubble && anyHalo) {
                    bool haloCompatible = false;
                    if (hKeep.kind != TextHaloKind::None && hJoin.kind != TextHaloKind::None) {
                        haloCompatible = (hKeep.kind == hJoin.kind);
                    } else {
                        const TextHaloKind activeHalo =
                            hKeep.kind != TextHaloKind::None ? hKeep.kind : hJoin.kind;
                        const auto& otherApp = hKeep.kind != TextHaloKind::None ? aJoin : aKeep;
                        const auto& otherBubble = hKeep.kind != TextHaloKind::None ? bJoin : bKeep;
                        const auto& otherHalo = hKeep.kind != TextHaloKind::None ? hJoin : hKeep;
                        const bool otherTrueBubble =
                            otherBubble.strict && !otherHalo.complexBackground && !otherHalo.halftoneBackground;
                        // Allow a haloed column to merge with an immediately adjacent column sitting
                        // on a bright/dark part of the same split/gradient panel, never crossing into
                        // an unrelated strictly-enclosed speech bubble.
                        if (!otherTrueBubble && spacing <= LONG(strip * .72f) &&
                            (topAligned || centerAligned)) {
                            if (!otherApp.hasInk) {
                                haloCompatible = true;
                            } else {
                                const int bgL = lumOf(otherApp.bgR, otherApp.bgG, otherApp.bgB);
                                const int inkL = lumOf(otherApp.inkR, otherApp.inkG, otherApp.inkB);
                                haloCompatible =
                                    (activeHalo == TextHaloKind::DarkCoreLightHalo && inkL < bgL && bgL >= 145) ||
                                    (activeHalo == TextHaloKind::LightCoreDarkHalo && inkL > bgL && bgL <= 110);
                            }
                        }
                    }
                    const bool tightFloatingGeometry =
                        (topAligned && spacing <= LONG(strip * .85f)) ||
                        (centerAligned && spacing <= LONG(strip * .65f) && overlap * 100 >= minH * 55);
                    if (haloCompatible && tightFloatingGeometry)
                        canMerge = true;
                } else if (!bothStrictBubble && !bKeep.strict && !bJoin.strict &&
                           (!bKeep.enclosed && !bJoin.enclosed || hKeep.complexBackground ||
                            hJoin.complexBackground || !AppearanceMatches(aKeep, aJoin) ||
                            HasVerticalSeparator(image, join.rect, keep.rect))) {
                    // Bubble-less plain floating columns over dark/rainy/textured/gradient artwork
                    // (e.g. white text on dark rainy night or black text crossing a background line).
                    bool samePolarity = false;
                    if (aKeep.hasInk && aJoin.hasInk) {
                        const int polA = lumOf(aKeep.bgR, aKeep.bgG, aKeep.bgB) -
                                         lumOf(aKeep.inkR, aKeep.inkG, aKeep.inkB);
                        const int polB = lumOf(aJoin.bgR, aJoin.bgG, aJoin.bgB) -
                                         lumOf(aJoin.inkR, aJoin.inkG, aJoin.inkB);
                        const int inkDiff = std::abs(aKeep.inkR - aJoin.inkR) +
                                            std::abs(aKeep.inkG - aJoin.inkG) +
                                            std::abs(aKeep.inkB - aJoin.inkB);
                        samePolarity = ((polA >= 40 && polB >= 40) || (polA <= -40 && polB <= -40)) &&
                                       inkDiff <= 96;
                    }
                    const bool freeFloating = !bKeep.enclosed && !bJoin.enclosed;
                    if (samePolarity && topAligned && spacing <= LONG(strip * .65f) &&
                        joinStrip >= strip * .72f && joinStrip <= strip * 1.38f &&
                        (freeFloating ||
                         !HasBubbleBoundaryBetween(image, joinRightCol, keepLeftCol, aKeep, strip)))
                        canMerge = true;
                }
                if (!canMerge) {
                    if (AppearanceMatches(aKeep, aJoin) &&
                        !HasVerticalSeparator(image, joinRightCol, keepLeftCol) &&
                        !HasBubbleBoundaryBetween(image, joinRightCol, keepLeftCol, aKeep, strip))
                        canMerge = true;
                }
                if (!canMerge) {
                    ++j;
                    continue;
                }
                // Never jump over another intervening region sitting between join and keep, ignoring
                // narrow unabsorbed furigana strips or boxes already overlapping keep/join.
                RECT joined{};
                UnionRect(&joined, &keep.rect, &join.rect);
                bool crossesOther = false;
                for (size_t k = 0; k < regions.size(); ++k) {
                    if (k == i || k == j)
                        continue;
                    const RECT& kr = regions[k].rect;
                    if (regions[k].lines.size() == 1 && Height(kr) > Width(kr) &&
                        float(Width(kr)) <= strip * .55f)
                        continue;
                    RECT ovKeep{}, ovJoin{};
                    if (IntersectRect(&ovKeep, &keep.rect, &kr) || IntersectRect(&ovJoin, &join.rect, &kr))
                        continue;
                    RECT inter{};
                    if (IntersectRect(&inter, &joined, &kr)) {
                        const long long ia = 1LL * Width(inter) * Height(inter);
                        const long long ka = 1LL * Width(kr) * Height(kr);
                        if (ka > 0 && ia * 10 >= ka * 4) {
                            crossesOther = true;
                            break;
                        }
                    }
                }
                if (crossesOther) {
                    ++j;
                    continue;
                }
                keep.obb = {};
                keep.text += ' ';
                keep.text += join.text;
                const size_t prevLineCount = keep.lines.size();
                keep.lines.insert(keep.lines.end(), join.lines.begin(), join.lines.end());
                keep.rect = joined;
                keep.confidence =
                    (keep.confidence * float(prevLineCount) + join.confidence * float(join.lines.size())) /
                    float(keep.lines.size());
                if (regionHalos[i].kind == TextHaloKind::None && regionHalos[j].kind != TextHaloKind::None)
                    regionHalos[i] = regionHalos[j];
                regionHalos[i].complexBackground =
                    regionHalos[i].complexBackground || regionHalos[j].complexBackground;
                regionHalos[i].halftoneBackground =
                    regionHalos[i].halftoneBackground || regionHalos[j].halftoneBackground;
                if (regionAppearances[j].hasInk && !regionAppearances[i].hasInk)
                    regionAppearances[i] = regionAppearances[j];
                regionBubbles[i].enclosed = regionBubbles[i].enclosed && regionBubbles[j].enclosed;
                regionBubbles[i].strict = regionBubbles[i].strict && regionBubbles[j].strict;
                regions.erase(regions.begin() + j);
                regionAppearances.erase(regionAppearances.begin() + j);
                regionHalos.erase(regionHalos.begin() + j);
                regionBubbles.erase(regionBubbles.begin() + j);
                j = i + 1;
            }
        }
        // A strip is one glyph wide, so the column width is the glyph size the layout must follow. The
        // column height measures the whole run instead and would inflate the face far past the balloon.
        for (auto& region : regions) {
            if (!strips(region))
                continue;
            std::vector<int> widths;
            for (auto line : region.lines)
                widths.push_back(Width(line));
            std::sort(widths.begin(), widths.end());
            region.lineHeight = float(widths[widths.size() / 2]);
        }
    }
    if (!allUnread) {
        auto isSandwichedBetweenWords = [&](const TextRegion& target) {
            const int th = std::max(8, Height(target.rect));
            const int maxGap = std::max(14, int(th * 1.2f));
            bool hasLeft = false, hasRight = false;
            for (const auto& other : regions) {
                if (&other == &target || IsUnreadText(other.text) || other.confidence < .80f ||
                    other.text.size() < 2)
                    continue;
                const int ovY =
                    std::min(target.rect.bottom, other.rect.bottom) - std::max(target.rect.top, other.rect.top);
                if (ovY * 2 < std::min(Height(target.rect), Height(other.rect)))
                    continue;
                const int leftGap = target.rect.left - other.rect.right;
                const int rightGap = other.rect.left - target.rect.right;
                if (leftGap >= -2 && leftGap <= maxGap)
                    hasLeft = true;
                if (rightGap >= -2 && rightGap <= maxGap)
                    hasRight = true;
            }
            return hasLeft && hasRight;
        };
        std::vector<unsigned char> drop(regions.size(), 0);
        for (size_t idx = 0; idx < regions.size(); ++idx) {
            const auto& r = regions[idx];
            if (r.lines.size() != 1 || IsUnreadText(r.text))
                continue;
            int cjkOrComplex = 0, alnum = 0, alpha = 0, printable = 0;
            for (size_t i = 0; i < r.text.size();) {
                const uint32_t cp = NextCodePoint(r.text, i);
                if (cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n')
                    continue;
                ++printable;
                if (cp >= 0x0370)
                    ++cjkOrComplex;
                else if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) {
                    ++alpha;
                    ++alnum;
                } else if (cp >= '0' && cp <= '9') {
                    ++alnum;
                }
            }
            const int rw = Width(r.rect), rh = Height(r.rect);
            // Standalone near-square low-confidence single-glyph detections (including unified-model
            // CJK hallucinations on sun/monitor/gear icons) are icons, not translatable text.
            if (rw <= rh * 2 && rw <= 44 && printable == 1 && r.confidence < .68f &&
                !isSandwichedBetweenWords(r)) {
                drop[idx] = 1;
                continue;
            }
            if (cjkOrComplex > 0)
                continue;
            // Standalone low-confidence 1-2 character fragments on UI surfaces are misread icons
            // (sun/moon toggles, dropdown chevrons, timeline dots).
            if (r.confidence < .68f && alnum <= 2 && printable <= 3 && !isSandwichedBetweenWords(r)) {
                drop[idx] = 1;
                continue;
            }
            // An isolated near-square icon badge read as a single ASCII letter (e.g. paper-plane -> "D")
            // or a lone asterisk/dot with sub-0.90 confidence is artwork, not translatable prose.
            if (rw <= rh * 2 && rw <= 44 && r.confidence < .90f && !isSandwichedBetweenWords(r) &&
                ((printable == 1 && alpha == 1) || (alnum == 0 && printable == 1 && r.confidence < .80f)))
                drop[idx] = 1;
        }
        std::vector<TextRegion> kept;
        kept.reserve(regions.size());
        for (size_t idx = 0; idx < regions.size(); ++idx)
            if (!drop[idx])
                kept.push_back(std::move(regions[idx]));
        regions = std::move(kept);
    }
    for (size_t i = 0; i < regions.size(); ++i)
        regions[i].id = int(i + 1);
    return regions;
}
std::vector<std::string> DetectScriptLanguages(const std::vector<TextRegion>& regions, int ocrHint,
                                               std::string_view sourceHint) {
    struct RegionCounts {
        int kana{};
        int hangul{};
        int han{};
        int cyrillic{};
        int ukrainian{};
        int arabic{};
        int hebrew{};
        int thai{};
        int greek{};
        int devanagari{};
        int vietnamese{};
        int latinLetters{};
        int latinWords{};
    };
    std::vector<RegionCounts> perRegion;
    perRegion.reserve(regions.size());
    bool anyKana = false;
    bool anyNonLatin = false;
    for (const auto& r : regions) {
        if (r.text.empty())
            continue;
        RegionCounts c;
        int curWordLen = 0;
        auto flushWord = [&] {
            if (curWordLen >= 2)
                ++c.latinWords;
            curWordLen = 0;
        };
        for (size_t i = 0; i < r.text.size();) {
            const uint32_t cp = NextCodePoint(r.text, i);
            const bool isAsciiAlpha = (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
            const bool isLatinExt = (cp >= 0x00C0 && cp <= 0x024F) || (cp >= 0x1E00 && cp <= 0x1EFF);
            if ((cp >= 0x3040 && cp <= 0x309F) || (cp >= 0x30A0 && cp <= 0x30FF) ||
                (cp >= 0xFF65 && cp <= 0xFF9F)) {
                flushWord();
                ++c.kana;
                anyKana = true;
                anyNonLatin = true;
            } else if ((cp >= 0xAC00 && cp <= 0xD7AF) || (cp >= 0x1100 && cp <= 0x11FF) ||
                       (cp >= 0x3130 && cp <= 0x318F)) {
                flushWord();
                ++c.hangul;
                anyNonLatin = true;
            } else if ((cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF)) {
                flushWord();
                ++c.han;
                anyNonLatin = true;
            } else if ((cp >= 0x0400 && cp <= 0x04FF) || (cp >= 0x0500 && cp <= 0x052F)) {
                flushWord();
                ++c.cyrillic;
                if (cp == 0x0404 || cp == 0x0454 || cp == 0x0406 || cp == 0x0456 || cp == 0x0407 ||
                    cp == 0x0457 || cp == 0x0490 || cp == 0x0491)
                    ++c.ukrainian;
                anyNonLatin = true;
            } else if ((cp >= 0x0600 && cp <= 0x06FF) || (cp >= 0x0750 && cp <= 0x077F) ||
                       (cp >= 0x08A0 && cp <= 0x08FF)) {
                flushWord();
                ++c.arabic;
                anyNonLatin = true;
            } else if (cp >= 0x0590 && cp <= 0x05FF) {
                flushWord();
                ++c.hebrew;
                anyNonLatin = true;
            } else if (cp >= 0x0E00 && cp <= 0x0E7F) {
                flushWord();
                ++c.thai;
                anyNonLatin = true;
            } else if (cp >= 0x0370 && cp <= 0x03FF) {
                flushWord();
                ++c.greek;
                anyNonLatin = true;
            } else if (cp >= 0x0900 && cp <= 0x097F) {
                flushWord();
                ++c.devanagari;
                anyNonLatin = true;
            } else if (isAsciiAlpha || isLatinExt) {
                ++c.latinLetters;
                ++curWordLen;
                if ((cp >= 0x1EA0 && cp <= 0x1EF9) || cp == 0x0102 || cp == 0x0103 || cp == 0x0110 ||
                    cp == 0x0111 || cp == 0x0128 || cp == 0x0129 || cp == 0x0168 || cp == 0x0169 ||
                    cp == 0x01A0 || cp == 0x01A1 || cp == 0x01AF || cp == 0x01B0)
                    ++c.vietnamese;
            } else {
                flushWord();
            }
        }
        flushWord();
        perRegion.push_back(c);
    }
    std::vector<std::string> detected;
    auto pushUnique = [&](std::string_view code) {
        if (code.empty())
            return;
        if (std::find(detected.begin(), detected.end(), code) == detected.end())
            detected.emplace_back(code);
    };
    const bool latinHint = !sourceHint.empty() && sourceHint != "auto" && sourceHint != "zh-Hans" &&
                           sourceHint != "zh-Hant" && sourceHint != "ja" && sourceHint != "ko" &&
                           sourceHint != "ru" && sourceHint != "uk" && sourceHint != "bg" &&
                           sourceHint != "sr" && sourceHint != "be" && sourceHint != "ar" &&
                           sourceHint != "fa" && sourceHint != "ur" && sourceHint != "he" &&
                           sourceHint != "th" && sourceHint != "el" && sourceHint != "hi";
    for (const auto& c : perRegion) {
        if (c.kana > 0)
            pushUnique("ja");
        if (c.hangul > 0)
            pushUnique("ko");
        if (c.han > 0 && c.kana == 0) {
            if (ocrHint == OcrJapanese || sourceHint == "ja")
                pushUnique("ja");
            else if (!anyKana || c.han >= 8)
                pushUnique(sourceHint == "zh-Hant" ? "zh-Hant" : "zh-Hans");
        }
        if (c.arabic > 0)
            pushUnique(sourceHint == "fa" || sourceHint == "ur" ? sourceHint : "ar");
        if (c.hebrew > 0)
            pushUnique("he");
        if (c.thai > 0)
            pushUnique("th");
        if (c.greek > 0)
            pushUnique("el");
        if (c.devanagari > 0)
            pushUnique("hi");
        if (c.cyrillic > 0) {
            if (c.ukrainian > 0 || sourceHint == "uk")
                pushUnique("uk");
            else if (sourceHint == "bg" || sourceHint == "sr" || sourceHint == "be")
                pushUnique(sourceHint);
            else
                pushUnique("ru");
        }
        if (c.vietnamese > 0) {
            pushUnique("vi");
        } else if (c.latinLetters > 0) {
            const bool strongLatin = !anyNonLatin || (c.kana == 0 && c.hangul == 0 && c.han == 0 &&
                                                      c.cyrillic == 0 && c.arabic == 0 && c.thai == 0 &&
                                                      c.greek == 0 && c.devanagari == 0 &&
                                                      (c.latinWords >= 2 || c.latinLetters >= 6));
            if (strongLatin)
                pushUnique(latinHint ? sourceHint : "en");
        }
    }
    return detected;
}
BubbleCheck CheckBubbleEnclosure(const Image& image, RECT rect) {
    if (!Valid(rect) || image.bgra.size() != size_t(image.width) * image.height * 4)
        return {};
    const int rw = Width(rect), rh = Height(rect);
    std::array<size_t, 4096> hist{};
    size_t sampled = 0;
    auto key12 = [](const unsigned char* p) {
        return (int(p[2] >> 4) << 8) | (int(p[1] >> 4) << 4) | int(p[0] >> 4);
    };
    const int step = std::max(1, std::min(rw, rh) / 24);
    for (int y = rect.top; y < rect.bottom; y += step)
        for (int x = rect.left; x < rect.right; x += step) {
            ++hist[key12(&image.bgra[(size_t(y) * image.width + x) * 4])];
            ++sampled;
        }
    if (!sampled)
        return {};
    const int m = int(std::max_element(hist.begin(), hist.end()) - hist.begin());
    const int br = ((m >> 8) & 15) * 16 + 8;
    const int bg = ((m >> 4) & 15) * 16 + 8;
    const int bb = (m & 15) * 16 + 8;
    const int bgLum = (br + bg + bb) / 3;
    // Speech bubbles / narration boxes have clean white/near-white or solid dark interiors.
    if (bgLum > 42 && bgLum < 215)
        return {};
    size_t cleanCount = 0;
    for (int y = rect.top; y < rect.bottom; y += step)
        for (int x = rect.left; x < rect.right; x += step) {
            const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
            if (std::abs(int(p[2]) - br) + std::abs(int(p[1]) - bg) + std::abs(int(p[0]) - bb) < 40)
                ++cleanCount;
        }
    if (cleanCount * 100 < sampled * 42)
        return {};
    const LONG cx = (rect.left + rect.right) / 2;
    const LONG cy = (rect.top + rect.bottom) / 2;
    auto hitsWall = [&](LONG startX, LONG startY, int dx, int dy, int maxSteps) -> bool {
        int cleanSeen = 0;
        for (int s = 1; s <= maxSteps; ++s) {
            const LONG x = startX + dx * s;
            const LONG y = startY + dy * s;
            if (x < 0 || x >= image.width || y < 0 || y >= image.height)
                return false;
            const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
            const int d = std::abs(int(p[2]) - br) + std::abs(int(p[1]) - bg) + std::abs(int(p[0]) - bb);
            if (d < 40) {
                ++cleanSeen;
            } else if (d >= 64) {
                if (cleanSeen >= 3)
                    return true;
            }
        }
        return false;
    };
    const int vReach = std::clamp(std::max(36, rh / 2), 36, 56);
    const int hReach = std::clamp(std::max(48, rw), 48, 90);
    int hits = 0;
    hits += hitsWall(rect.left, cy, -1, 0, hReach) ? 1 : 0;
    hits += hitsWall(rect.right - 1, cy, 1, 0, hReach) ? 1 : 0;
    hits += hitsWall(cx, rect.top, 0, -1, vReach) ? 1 : 0;
    hits += hitsWall(cx, rect.bottom - 1, 0, 1, vReach) ? 1 : 0;
    const bool strict = hits == 4 && cleanCount * 100 >= sampled * 55;
    return {hits >= 3, strict};
}
bool LooksLikeJapaneseSfx(std::string_view utf8) {
    if (utf8.empty())
        return false;
    std::vector<char32_t> kana;
    int kanji = 0, asciiAlnum = 0, other = 0;
    bool hasProlonged = false, endsSmallTsu = false;
    for (size_t i = 0; i < utf8.size();) {
        const char32_t cp = NextCodePoint(utf8, i);
        if (cp == U' ' || cp == U'\t' || cp == U'\r' || cp == U'\n' || cp == 0x3000 ||
            cp == U'!' || cp == U'?' || cp == 0xFF01 || cp == 0xFF1F || cp == 0x2026 ||
            cp == 0x30FB || cp == U'~' || cp == 0x301C || cp == 0xFF5E || cp == U'.')
            continue;
        if (cp == 0x30FC || cp == 0x2015 || cp == 0x2500) {
            hasProlonged = true;
            continue;
        }
        if ((cp >= 0x3040 && cp <= 0x309F) || (cp >= 0x30A0 && cp <= 0x30FF) || (cp >= 0xFF65 && cp <= 0xFF9F)) {
            kana.push_back(cp);
            endsSmallTsu = (cp == 0x3063 || cp == 0x30C3);
        } else if ((cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF)) {
            ++kanji;
        } else if ((cp >= U'0' && cp <= U'9') || (cp >= U'A' && cp <= U'Z') || (cp >= U'a' && cp <= U'z')) {
            ++asciiAlnum;
        } else {
            ++other;
        }
    }
    if (kanji > 0 || asciiAlnum > 0 || other > 0 || kana.empty() || kana.size() > 10)
        return false;
    // Small-tsu ending on a short kana burst (e.g. ばっ, ぱっ, すっ, スッ, こくっ, すくっ, すんっ, ザザッ).
    if (endsSmallTsu && kana.size() <= 7)
        return true;
    // Prolonged sound mark in short pure-kana SFX (e.g. どーん, ドーン, ゴー, すぴー, ズバブーーッ).
    if (hasProlonged && kana.size() <= 7)
        return true;
    // Repeated syllable or repeated character (e.g. ガタガタ, ブルブル, チチチ, カキカキ, ああお, おおお, ひそそ).
    if (kana.size() >= 3) {
        bool allSame = std::all_of(kana.begin(), kana.end(), [&](char32_t c) { return c == kana[0]; });
        if (allSame)
            return true;
        if (kana.size() >= 4 && kana.size() % 2 == 0) {
            const size_t half = kana.size() / 2;
            if (std::equal(kana.begin(), kana.begin() + half, kana.begin() + half))
                return true;
        }
        if (kana[0] == kana[1] || kana.back() == kana[kana.size() - 2])
            return true;
    }
    if (kana.size() == 2 && kana[0] == kana[1])
        return true;
    // Common short 2-4 kana manga SFX roots when rendered outside a speech bubble.
    static constexpr std::u32string_view kShortSfx[]{
        U"ガタ", U"ガタガダ", U"カタ", U"ドン", U"バキ", U"ボキ", U"ズバ", U"スブー", U"ビキ", U"ピキ",
        U"カチ", U"パチ", U"カサ", U"ガサ", U"バサ", U"ボワン", U"ゴオ", U"ザザ", U"ギュ", U"ダダ",
        U"バタ", U"ドヤ", U"ドャ", U"ドサ", U"バタン", U"タタン", U"ダタン", U"ガラ", U"びた", U"すぴ",
        U"すく", U"すん", U"こく", U"カキ", U"ゴク", U"パク", U"モグ", U"チラ", U"ジロ", U"ギロ",
        U"ニヤ", U"ボソ", U"ムム", U"キョロ", U"チョロ", U"ポポ", U"パララ", U"ペラ", U"コツ", U"カン",
        U"タン", U"ポン", U"ピン", U"ブーン", U"キーン", U"シーン", U"ピタ", U"ひそ", U"ひそそ",
        U"たたた", U"あも"};
    const std::u32string_view sv(kana.data(), kana.size());
    for (auto pat : kShortSfx)
        if (sv == pat)
            return true;
    return false;
}
void FilterMangaRegions(std::vector<TextRegion>& regions, const Image& image,
                        std::vector<RECT>& uncoveredLines) {
    if (regions.empty())
        return;
    // 1. Absorb narrow furigana strips immediately beside wide vertical kanji/dialogue columns so they
    //    are cleanly erased without generating overlapping mini-translations.
    std::vector<unsigned char> absorbed(regions.size(), 0);
    for (size_t i = 0; i < regions.size(); ++i) {
        const auto& f = regions[i];
        if (f.lines.size() != 1 || Height(f.rect) < Width(f.rect) || Width(f.rect) > 16)
            continue;
        int fPrintable = 0;
        bool fHasKanji = false;
        for (size_t k = 0; k < f.text.size();) {
            const char32_t cp = NextCodePoint(f.text, k);
            if (cp == U' ' || cp == U'\t' || cp == U'\r' || cp == U'\n' || cp == 0x3000)
                continue;
            ++fPrintable;
            if ((cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF))
                fHasKanji = true;
        }
        if (fHasKanji && fPrintable >= 3 && f.confidence >= .88f)
            continue;
        for (size_t j = 0; j < regions.size(); ++j) {
            if (i == j || absorbed[j])
                continue;
            for (const RECT& col : regions[j].lines) {
                if (Width(col) < 16 || Height(col) <= Width(col))
                    continue;
                if (Width(f.rect) > LONG(float(Width(col)) * .60f))
                    continue;
                const LONG hGap = std::max(f.rect.left - col.right, col.left - f.rect.right);
                if (hGap > std::max<LONG>(10, LONG(float(Width(col)) * .55f)))
                    continue;
                if (f.rect.top >= col.top - 10 && f.rect.bottom <= col.bottom + 10) {
                    absorbed[i] = 1;
                    uncoveredLines.push_back(f.rect);
                    break;
                }
            }
            if (absorbed[i])
                break;
        }
    }
    // Compute median dialogue column width from multi-char vertical bubbles.
    std::vector<float> colWidths;
    for (size_t i = 0; i < regions.size(); ++i) {
        if (absorbed[i])
            continue;
        for (const RECT& col : regions[i].lines)
            if (Height(col) > Width(col) * 6 / 5 && Width(col) >= 12 && Width(col) <= 38)
                colWidths.push_back(float(Width(col)));
    }
    std::sort(colWidths.begin(), colWidths.end());
    const float medColW = colWidths.empty() ? 22.f : colWidths[colWidths.size() / 2];

    std::vector<TextRegion> kept;
    kept.reserve(regions.size());
    for (size_t i = 0; i < regions.size(); ++i) {
        if (absorbed[i])
            continue;
        const auto& r = regions[i];
        if (IsUnreadText(r.text)) {
            kept.push_back(r);
            continue;
        }
        int kanji = 0, printable = 0;
        for (size_t k = 0; k < r.text.size();) {
            const char32_t cp = NextCodePoint(r.text, k);
            if (cp == U' ' || cp == U'\t' || cp == U'\r' || cp == U'\n' || cp == 0x3000)
                continue;
            ++printable;
            if ((cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF))
                ++kanji;
        }
        if (r.confidence < .58f)
            continue;
        // Skip tiny low-confidence horizontal decorative background text (e.g. newspaper texture).
        if (r.lines.size() == 1 && Width(r.rect) > Height(r.rect) && Height(r.rect) <= 15 &&
            r.confidence < .88f)
            continue;
        const auto bubble = CheckBubbleEnclosure(image, r.rect);
        const int minDim = std::min(Width(r.rect), Height(r.rect));
        const bool giantDim = minDim >= std::max(46, int(std::lround(medColW * 2.0f)));
        if (r.lines.size() == 1 && LooksLikeJapaneseSfx(r.text)) {
            if (giantDim || !bubble.strict)
                continue;
        }
        if (r.lines.size() == 1 && giantDim && kanji == 0 && (printable <= 4 || r.confidence < .92f))
            continue;
        if (!bubble.enclosed) {
            if (r.lines.size() == 1 && giantDim && (kanji == 0 || printable <= 3 || r.confidence < .90f))
                continue;
            if (printable <= 2 && r.confidence < .72f)
                continue;
        }
        kept.push_back(r);
    }
    for (size_t i = 0; i < kept.size(); ++i) {
        kept[i].id = int(i + 1);
        // Extend short vertical haloed columns over an immediately attached vertical em-dash ("——")
        // whose thin 1-3 px dark stem surrounded by bright halo was omitted by the detector.
        auto& r = kept[i];
        if (r.lines.size() >= 2) {
            const auto regHalo = AnalyzeRegionHalo(image, r.lines, r.rect);
            if (regHalo.kind == TextHaloKind::DarkCoreLightHalo) {
                for (RECT& ln : r.lines) {
                    if (Height(ln) <= Width(ln) || ln.bottom >= r.rect.bottom - 16)
                        continue;
                    const LONG cx = (ln.left + ln.right) / 2;
                    const LONG halfBand = std::clamp<LONG>(Width(ln) / 3, 6, 14);
                    const LONG x0 = std::max<LONG>(0, cx - halfBand);
                    const LONG x1 = std::min<LONG>(image.width, cx + halfBand + 1);
                    const LONG yLimit = std::min<LONG>(image.height, r.rect.bottom);
                    int gapRows = 0, dashRows = 0;
                    LONG lastDashY = ln.bottom;
                    for (LONG y = ln.bottom; y < yLimit; ++y) {
                        int darkCount = 0, darkMinX = int(x1), darkMaxX = int(x0) - 1;
                        int brightLeft = 0, brightRight = 0;
                        for (LONG x = x0; x < x1; ++x) {
                            const auto* p = &image.bgra[(size_t(y) * size_t(image.width) + size_t(x)) * 4];
                            const int l = (int(p[2]) * 30 + int(p[1]) * 59 + int(p[0]) * 11) / 100;
                            if (l <= 95) {
                                ++darkCount;
                                darkMinX = std::min(darkMinX, int(x));
                                darkMaxX = std::max(darkMaxX, int(x));
                            }
                        }
                        bool isDashRow = false;
                        if (darkCount >= 1 && darkCount <= 5 && (darkMaxX - darkMinX) <= 5 &&
                            std::abs(((darkMinX + darkMaxX) / 2) - int(cx)) <= 6) {
                            for (int x = std::max(int(x0), darkMinX - 6); x < darkMinX; ++x) {
                                const auto* p = &image.bgra[(size_t(y) * size_t(image.width) + size_t(x)) * 4];
                                if ((int(p[2]) * 30 + int(p[1]) * 59 + int(p[0]) * 11) / 100 >= 205)
                                    ++brightLeft;
                            }
                            for (int x = darkMaxX + 1; x <= std::min(int(x1) - 1, darkMaxX + 6); ++x) {
                                const auto* p = &image.bgra[(size_t(y) * size_t(image.width) + size_t(x)) * 4];
                                if ((int(p[2]) * 30 + int(p[1]) * 59 + int(p[0]) * 11) / 100 >= 205)
                                    ++brightRight;
                            }
                            if (brightLeft >= 2 && brightRight >= 2)
                                isDashRow = true;
                        }
                        if (isDashRow) {
                            ++dashRows;
                            gapRows = 0;
                            lastDashY = y + 1;
                        } else if (dashRows == 0 && gapRows < 10) {
                            ++gapRows;
                        } else if (dashRows > 0 && gapRows < 4) {
                            ++gapRows;
                        } else {
                            break;
                        }
                    }
                    if (dashRows >= 16)
                        ln.bottom = std::min<LONG>(image.height, lastDashY + 4);
                }
            }
        }
    }
    regions = std::move(kept);
}
static TextDetection DetectLocal(const Image& image, std::stop_token stop, int mode, bool geometryOnly,
                                 bool preserveGeometry = false, bool retainLowConfidenceText = false,
                                 bool useManga = false, const std::vector<RECT>* precomputedBoxes = nullptr,
                                 const std::vector<TextLine>* precomputedLines = nullptr) {
    CheckStop(stop);
    if (image.width <= 0 || image.height <= 0 || image.bgra.size() != size_t(image.width) * image.height * 4)
        return {{}, "invalid-image"};
    if (!ValidOcrMode(mode))
        return {{}, "invalid-mode"};
    if (!geometryOnly && (mode == OcrAuto || mode == OcrDirectVision))
        return {{}, "direct-ai"};
    try {
        // The manga engine carries its own detector and recognizer; both routes share the geometry
        // clean-up and region grouping below so downstream code sees one format.
        auto lines = useManga ? RecognizeMangaBundled(image, stop)
                              : RecognizeBundled(image, mode, stop, geometryOnly, preserveGeometry,
                                                 retainLowConfidenceText, precomputedBoxes, precomputedLines);
        const auto unrecognizedLines = std::count_if(lines.begin(), lines.end(), [](const auto& line) {
            return line.text.find_first_not_of(" \t\r\n") == std::string::npos;
        });
        for (auto& line : lines) {
            if (line.obb.valid()) {
                line.obb = TightenOrientedBounds(line.obb, image);
                line.rect = BoundingRectOfObb(line.obb, image.width, image.height);
                continue;
            }
            line.rect = TightGlyphBounds(line.rect, image);
            line.rect.left = std::max(0L, line.rect.left - 1);
            line.rect.top = std::max(0L, line.rect.top - 1);
            line.rect.right = std::min<LONG>(image.width, line.rect.right + 1);
            line.rect.bottom = std::min<LONG>(image.height, line.rect.bottom + 1);
        }
        auto regions = GroupTextLines(std::move(lines), image);
        std::vector<RECT> uncoveredLines;
        if (useManga && !geometryOnly)
            FilterMangaRegions(regions, image, uncoveredLines);
        constexpr size_t kMaxRegions = 1024;
        constexpr size_t kMaxTextBytes = 512 * 1024;
        size_t textBytes = 0;
        for (const auto& r : regions)
            textBytes += r.text.size();
        if (regions.size() > kMaxRegions || textBytes > kMaxTextBytes) {
            const size_t originalRegions = regions.size();
            std::vector<size_t> order(originalRegions);
            for (size_t i = 0; i < originalRegions; ++i)
                order[i] = i;
            auto regionScore = [](const TextRegion& reg) -> double {
                const double area =
                    double(std::max(1, Width(reg.rect))) * double(std::max(1, Height(reg.rect)));
                const double conf =
                    std::isfinite(reg.confidence) ? std::clamp(double(reg.confidence), 0.1, 1.0) : 0.1;
                const double textBoost =
                    IsUnreadText(reg.text) ? 1.0 : (1.0 + std::min(2.0, double(reg.text.size()) / 32.0));
                return area * conf * textBoost;
            };
            std::stable_sort(order.begin(), order.end(), [&](size_t lhs, size_t rhs) {
                const bool lhsReadable = !IsUnreadText(regions[lhs].text);
                const bool rhsReadable = !IsUnreadText(regions[rhs].text);
                if (lhsReadable != rhsReadable)
                    return lhsReadable && !rhsReadable;
                return regionScore(regions[lhs]) > regionScore(regions[rhs]);
            });
            std::vector<unsigned char> keep(originalRegions, 0);
            size_t keptCount = 0;
            size_t keptBytes = 0;
            for (size_t idx : order) {
                if (keptCount >= kMaxRegions)
                    break;
                const size_t bytes = regions[idx].text.size();
                if (keptBytes + bytes > kMaxTextBytes)
                    continue;
                keep[idx] = 1;
                ++keptCount;
                keptBytes += bytes;
            }
            std::vector<TextRegion> capped;
            capped.reserve(keptCount);
            for (size_t i = 0; i < originalRegions; ++i) {
                if (keep[i]) {
                    capped.push_back(std::move(regions[i]));
                    capped.back().id = int(capped.size());
                }
            }
            DiagnosticEvent("ocr_regions_capped", {{"original_regions", originalRegions},
                                                   {"kept_regions", capped.size()},
                                                   {"original_text_bytes", textBytes},
                                                   {"kept_text_bytes", keptBytes}});
            regions = std::move(capped);
        }
        if (regions.empty())
            return {{}, "no-text"};
        for (auto& r : regions) {
            if (geometryOnly || r.text.find_first_not_of(" \t\r\n") == std::string::npos)
                r.text.clear();
            int x = std::min(999, MulDiv(r.rect.left, 1000, image.width)),
                y = std::min(999, MulDiv(r.rect.top, 1000, image.height));
            r.imageBox = {x, y, std::max(1, MulDiv(r.rect.right, 1000, image.width) - x),
                          std::max(1, MulDiv(r.rect.bottom, 1000, image.height) - y)};
        }
        const bool onlyGeometry =
            std::all_of(regions.begin(), regions.end(), [](const auto& r) { return r.text.empty(); });
        auto detectedLangs = onlyGeometry ? std::vector<std::string>{} : DetectScriptLanguages(regions, mode);
        return {std::move(regions), geometryOnly || onlyGeometry ? "local-geometry-ai" : "bundled-ocr",
                size_t(unrecognizedLines), std::move(detectedLangs), std::move(uncoveredLines)};
    } catch (const Cancelled&) {
        throw;
    } catch (const AppError& e) {
        CheckStop(stop);
        DiagnosticSpan failure("ocr_fallback");
        failure.Fail(e);
        return {{}, "ocr-unavailable"};
    } catch (const std::exception&) {
        CheckStop(stop);
        DiagnosticEvent("ocr_fallback", {{"reason", "ocr_unavailable"}});
        return {{}, "ocr-unavailable"};
    }
}
TextDetection DetectText(const Image& image, std::stop_token stop, int mode) {
    return DetectLocal(image, stop, mode, false);
}
TextDetection DetectTextGeometry(const Image& image, std::stop_token stop) {
    return DetectLocal(image, stop, 0, true);
}
TextDetection DetectTextForTranslation(const Image& image, std::stop_token stop, int mode) {
    return DetectLocal(image, stop, mode, mode == OcrAuto || mode == OcrDirectVision, true);
}
TextDetection DetectOcrText(const Image& image, std::stop_token stop, int language) {
    if (!IsLocalOcrLanguage(language))
        throw AppError("ocr", "OCR 文字翻译需要选择有效的本地识别语言");
    // The page shape decides the engine, and the detected boxes already describe it. A full general pass
    // recognizes every line three times over, so starting there costs seconds of work that a manga page
    // discards. Detection first keeps the spent time inside the engine that actually reads the page, and
    // the boxes travel on so the routed pass repeats no detector run.
    auto shapeLines = RecognizeBundled(image, language, stop, true);
    std::vector<RECT> detectedBoxes;
    detectedBoxes.reserve(shapeLines.size());
    for (const auto& line : shapeLines)
        detectedBoxes.push_back(line.rect);
    // Routing follows the measured page shape: true vertical columns (Height > 1.2 * Width) decide
    // the engine without a second detection budget. Explicit Japanese accepts a 30% vertical share;
    // local-auto requires stronger vertical evidence so square UI badges or short horizontal tokens
    // do not misroute into the Japanese-only manga recognizer.
    size_t vertical = 0;
    double vertArea = 0.0, horizArea = 0.0;
    for (const auto& line : shapeLines) {
        const bool isVert = line.obb.valid() ? (line.obb.height > line.obb.width * 1.2f)
                                             : (Height(line.rect) * 5 > Width(line.rect) * 6);
        const double boxArea =
            double(std::max(1, Width(line.rect))) * double(std::max(1, Height(line.rect)));
        if (isVert) {
            ++vertical;
            vertArea += boxArea;
        } else if (Height(line.rect) > 15 || Width(line.rect) > 90) {
            horizArea += boxArea;
        }
    }
    const double share = detectedBoxes.empty() ? 0.0 : double(vertical) / double(detectedBoxes.size());
    const double areaShare = (vertArea + horizArea) > 0.0 ? vertArea / (vertArea + horizArea) : 0.0;
    const bool mangaCapable = language == OcrLocalAuto || language == OcrJapanese;
    const bool mangaCandidate =
        language == OcrJapanese
            ? (share >= .30 || areaShare >= .30)
            : (vertical >= 2 && (share >= .40 || (vertical >= 5 && areaShare >= .32))) ||
              (detectedBoxes.size() == 1 && vertical == 1 &&
               Height(detectedBoxes.front()) > Width(detectedBoxes.front()) * 2);
    if (detectedBoxes.empty() || !mangaCandidate || !mangaCapable || !MangaOcrAvailable()) {
        DiagnosticEvent("ocr_route", {{"engine", "general"},
                                      {"reason", detectedBoxes.empty() ? "no_regions"
                                                 : !mangaCandidate     ? "horizontal"
                                                 : !mangaCapable       ? "language"
                                                                       : "manga_unavailable"},
                                      {"vertical_share", share},
                                      {"regions", detectedBoxes.size()}});
        return DetectLocal(image, stop, language, false, true, true, false,
                           detectedBoxes.empty() ? nullptr : &detectedBoxes,
                           shapeLines.empty() ? nullptr : &shapeLines);
    }
    CheckStop(stop);
    DiagnosticSpan manga("ocr_manga");
    auto located = DetectLocal(image, stop, language, false, true, true, true);
    double mangaConfidenceSum = 0.0;
    size_t mangaNonEmpty = 0;
    double vertConfidenceSum = 0.0;
    size_t vertHighCount = 0;
    size_t vertCount = 0;
    for (const auto& region : located.regions) {
        if (!region.text.empty()) {
            mangaConfidenceSum += region.confidence;
            ++mangaNonEmpty;
            if (Height(region.rect) > Width(region.rect)) {
                vertConfidenceSum += region.confidence;
                ++vertCount;
                if (region.confidence >= .82f)
                    ++vertHighCount;
            }
        }
    }
    const double mangaMeanConfidence = mangaNonEmpty ? mangaConfidenceSum / double(mangaNonEmpty) : 0.0;
    const double vertMeanConfidence = vertCount ? vertConfidenceSum / double(vertCount) : 0.0;
    const bool keepMangaForVertical = vertHighCount >= 2 && vertMeanConfidence >= .78;
    if (located.regions.empty() ||
        (language == OcrLocalAuto && !keepMangaForVertical && mangaMeanConfidence < .75)) {
        const char* fallbackReason = located.regions.empty() ? "manga_empty" : "manga_low_confidence";
        manga.End("ok", {{"regions", located.regions.size()}, {"mean_confidence", mangaMeanConfidence}});
        DiagnosticEvent("ocr_route", {{"engine", "general"},
                                      {"reason", fallbackReason},
                                      {"vertical_share", share},
                                      {"mean_confidence", mangaMeanConfidence}});
        return DetectLocal(image, stop, language, false, true, true, false, &detectedBoxes,
                           shapeLines.empty() ? nullptr : &shapeLines);
    }
    manga.End("ok", {{"regions", located.regions.size()}, {"mean_confidence", mangaMeanConfidence}});
    DiagnosticEvent("ocr_route", {{"engine", "manga"},
                                  {"reason", "vertical_columns"},
                                  {"vertical_share", share},
                                  {"regions", located.regions.size()}});
    return located;
}

} // namespace sat
