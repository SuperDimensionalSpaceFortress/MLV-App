// PIXEL-MAP-OUTSIDE-PIXEL-WRAPS-ROW-1: a pixel map belongs to a camera and a raw size, the picture is a crop of it. So a map
// holds pixels beside the picture. interpolate_focus_pixel_map and interpolate_bad_pixel_map (src/mlv/llrawproc/pixelproc.c)
// must skip them: x + y*w of a pixel beside the picture is the place of a healthy pixel in another row.
//
// Every picture is flat (3000) with "peaks" (9000) at the places a wrong correction would hit. A correction in a flat
// surrounding writes 3000, so a peak that is gone is a changed pixel. The picture lies between guard cells in one allocation.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include <QDir>

extern "C" {
#include "../../src/mlv/llrawproc/pixelproc.h"
}

namespace
{

constexpr uint16_t kFlat = 3000;
constexpr uint16_t kPeak = 9000;
constexpr int kBlack = 2048;

constexpr int kW = 32;
constexpr int kH = 24;
constexpr uint16_t kPanX = 76; // the crop offset is 80, 28: x rounds up to a multiple of 8, y down to an even number
constexpr uint16_t kPanY = 29;
constexpr int kCropX = 80;
constexpr int kCropY = 28;

struct Luts
{
    Luts() : raw2ev(get_raw2ev(kBlack)), ev2raw(get_ev2raw(kBlack)) {}
    ~Luts() { free_luts(raw2ev, ev2raw); }
    Luts(const Luts &) = delete;
    Luts & operator=(const Luts &) = delete;
    int * raw2ev;
    int * ev2raw;
};

struct Combination
{
    bool focus;
    int method;
    int dualIso;
    std::string text() const
    {
        return std::string(focus ? "focus" : "bad") + " method=" + std::to_string(method) + " dual_iso=" + std::to_string(dualIso);
    }
};

const Combination kCombinations[] = {
    { true, 0, 0 },  { true, 1, 0 },  { true, 2, 0 },  { true, 0, 1 },
    { false, 0, 0 }, { false, 1, 0 }, { false, 2, 0 }, { false, 0, 1 },
};

struct Picture
{
    Picture(int width, int height)
        : w(width), h(height), guard(4 * width), cells(static_cast<std::size_t>(width) * height + 2 * guard, kFlat)
    {
    }
    // The index the unrepaired code uses for the pixel x, y, also when the pixel is outside.
    long long indexOf(long long x, long long y) const { return x + y * w; }
    bool holds(long long index) const { return index >= 0 && index < static_cast<long long>(w) * h; }
    void peakAt(long long index)
    {
        if (holds(index)) cells[guard + static_cast<std::size_t>(index)] = kPeak;
    }
    uint16_t at(int x, int y) const { return cells[guard + static_cast<std::size_t>(indexOf(x, y))]; }

    int w;
    int h;
    std::size_t guard;
    std::vector<uint16_t> cells;
};

// Every changed cell as " index=<i>(<before>-><after>)"; i counts from the first pixel of the picture. "" when equal.
std::string changedCells(const Picture & before, const Picture & after)
{
    std::string text;
    for (std::size_t n = 0; n < before.cells.size(); ++n)
    {
        if (before.cells[n] == after.cells[n]) continue;
        text += " index=" + std::to_string(static_cast<long long>(n) - static_cast<long long>(before.guard)) + "("
              + std::to_string(before.cells[n]) + "->" + std::to_string(after.cells[n]) + ")";
    }
    return text;
}

void correct(const Combination & c, std::vector<pixel_xy> pixels, Picture & picture, uint16_t panX, uint16_t panY, const Luts & luts)
{
    pixel_map map = {};
    map.type = c.focus ? PIX_FOCUS : PIX_BAD;
    map.count = pixels.size();
    map.capacity = pixels.size();
    map.pixels = pixels.data();
    (c.focus ? interpolate_focus_pixel_map : interpolate_bad_pixel_map)(
        &map, picture.cells.data() + picture.guard, static_cast<uint16_t>(picture.w), static_cast<uint16_t>(picture.h), panX, panY,
        c.method, c.dualIso, luts.raw2ev, luts.ev2raw);
}

pixel_xy mapPixel(int x, int y) { return pixel_xy{ x + kCropX, y + kCropY }; }

struct Place
{
    int x;
    int y;
};

// One map pixel for each call, a peak at x + y*w. Fails with the text of every case that changed a cell.
void requireNothingChanges(const char * row, const std::vector<Place> & places)
{
    const Luts luts;
    std::string failures;
    for (const Combination & c : kCombinations)
    {
        int changed = 0;
        for (const Place & p : places)
        {
            Picture picture(kW, kH);
            picture.peakAt(picture.indexOf(p.x, p.y));
            const Picture before = picture;
            correct(c, { mapPixel(p.x, p.y) }, picture, kPanX, kPanY, luts);
            const std::string cells = changedCells(before, picture);
            if (cells.empty()) continue;
            ++changed;
            failures += "\n  " + c.text() + " x=" + std::to_string(p.x) + " y=" + std::to_string(p.y) + cells;
        }
        std::printf("PIXEL_MAP_OUTSIDE row=%s %s changed=%d of %d\n", row, c.text().c_str(), changed, static_cast<int>(places.size()));
    }
    std::fflush(stdout);
    ASSERT_EQ(std::string(), failures);
}

std::vector<Place> everyPairOf(const std::vector<int> & xs, const std::vector<int> & ys)
{
    std::vector<Place> places;
    for (const int x : xs)
    {
        for (const int y : ys) places.push_back({ x, y });
    }
    return places;
}

struct CurrentFolderScope
{
    explicit CurrentFolderScope(const QString & folder) : previous(QDir::currentPath()), entered(QDir::setCurrent(folder)) {}
    ~CurrentFolderScope() { QDir::setCurrent(previous); }
    CurrentFolderScope(const CurrentFolderScope &) = delete;
    CurrentFolderScope & operator=(const CurrentFolderScope &) = delete;
    QString previous;
    bool entered;
};

struct LoadedFocusMap
{
    LoadedFocusMap() { map.type = PIX_FOCUS; }
    ~LoadedFocusMap() { reset_fpm_status(&map, &status); }
    LoadedFocusMap(const LoadedFocusMap &) = delete;
    LoadedFocusMap & operator=(const LoadedFocusMap &) = delete;
    pixel_map map = {};
    int status = 0;
};

} // namespace

TEST(PixelMapOutsidePicture, APixelRightOfThePictureChangesNothing)
{
    requireNothingChanges("right", everyPairOf({ kW, kW + 1, kW + 7, 2 * kW - 1, 2 * kW + 5 }, { 0, 1, 2, 3, kH - 3, kH - 2 }));
}

TEST(PixelMapOutsidePicture, APixelLeftOfThePictureChangesNothing)
{
    requireNothingChanges("left", everyPairOf({ -1, -5, -(kW - 1), -(kW + 3) }, { 1, 2, 3, kH - 3, kH - 2, kH - 1 }));
}

TEST(PixelMapOutsidePicture, OutsidePixelsBetweenInsidePixelsChangeNothing)
{
    const std::vector<pixel_xy> inside = { mapPixel(10, 10), mapPixel(20, 14) };
    const pixel_xy right = mapPixel(kW + 7, 2);
    const pixel_xy left = mapPixel(-5, 2);
    const std::vector<pixel_xy> behind = { inside[0], inside[1], right, left };
    // An outside pixel must not end the list: the last inside pixel comes after both.
    const std::vector<pixel_xy> between = { inside[0], right, left, inside[1] };

    const Luts luts;
    std::string failures;
    for (const Combination & c : kCombinations)
    {
        Picture start(kW, kH);
        start.peakAt(start.indexOf(10, 10));
        start.peakAt(start.indexOf(20, 14));
        start.peakAt(start.indexOf(kW + 7, 2)); // the pixel 7, 3
        start.peakAt(start.indexOf(-5, 2));     // the pixel 27, 1
        Picture expected = start;
        correct(c, inside, expected, kPanX, kPanY, luts);
        ASSERT_EQ(kFlat, expected.at(10, 10)); // the two inside pixels were corrected
        ASSERT_EQ(kFlat, expected.at(20, 14));
        for (const auto * mixed : { &behind, &between })
        {
            Picture actual = start;
            correct(c, *mixed, actual, kPanX, kPanY, luts);
            const std::string cells = changedCells(expected, actual);
            if (!cells.empty()) failures += "\n  " + c.text() + (mixed == &behind ? " behind" : " between") + cells;
        }
    }
    ASSERT_EQ(std::string(), failures);
}

// 2^27 rows of 32 pixels are 2^32 pixels, so y*w in an int comes back to row 10. The overflow is undefined behaviour in the
// unrepaired code, so what that code does here depends on the compiler.
TEST(PixelMapOutsidePicture, ARowNumberThatOverflowsChangesNothing)
{
    const Luts luts;
    std::string failures;
    for (const Combination & c : kCombinations)
    {
        if (c.method != 0 || c.dualIso) continue;
        Picture picture(kW, kH);
        picture.peakAt(picture.indexOf(2, 10));
        const Picture before = picture;
        correct(c, { mapPixel(2, 134217728 + 10) }, picture, kPanX, kPanY, luts);
        const std::string cells = changedCells(before, picture);
        std::printf("PIXEL_MAP_OUTSIDE row=overflow %s changed=%s\n", c.text().c_str(), cells.empty() ? " none" : cells.c_str());
        if (!cells.empty()) failures += "\n  " + c.text() + cells;
    }
    std::fflush(stdout);
    ASSERT_EQ(std::string(), failures);
}

// The map the app ships for the EOS M at 1352 x 2162, with the picture that starts at 72, 28.
TEST(PixelMapOutsidePicture, AShippedMapChangesOnlyItsOwnPixels)
{
    const CurrentFolderScope folder(repo_file_path(QStringLiteral("pixel_maps")));
    ASSERT_TRUE(folder.entered);
    LoadedFocusMap loaded;
    prepare_focus_pixel_map(&loaded.map, &loaded.status, 0x80000331, 1352, 2162, 0, 0);
    ASSERT_EQ(2, loaded.status); // 2: read from the file; this size has no built-in pattern
    ASSERT_TRUE(loaded.map.count > 0);

    Picture picture(1280, 2134);
    std::vector<char> own(static_cast<std::size_t>(picture.w) * picture.h, 0); // the map pixels inside the picture
    const auto insidePicture = [&picture](int x, int y) { return x >= 0 && x < picture.w && y >= 0 && y < picture.h; };
    for (std::size_t m = 0; m < loaded.map.count; ++m)
    {
        const int x = loaded.map.pixels[m].x - 72;
        const int y = loaded.map.pixels[m].y - 28;
        if (insidePicture(x, y)) own[static_cast<std::size_t>(picture.indexOf(x, y))] = 1;
    }
    std::vector<std::size_t> peaks;
    for (std::size_t m = 0; m < loaded.map.count; ++m)
    {
        const int x = loaded.map.pixels[m].x - 72;
        const int y = loaded.map.pixels[m].y - 28;
        const long long index = picture.indexOf(x, y);
        if (insidePicture(x, y) || !picture.holds(index) || own[static_cast<std::size_t>(index)]) continue;
        if (picture.cells[picture.guard + static_cast<std::size_t>(index)] == kPeak) continue;
        picture.peakAt(index);
        peaks.push_back(static_cast<std::size_t>(index));
    }
    ASSERT_EQ(kPeak, picture.at(7, 4)); // from the map pixel 1359, 31

    const Picture before = picture;
    const Luts luts;
    correct({ true, 0, 0 }, std::vector<pixel_xy>(loaded.map.pixels, loaded.map.pixels + loaded.map.count), picture, 72, 28, luts);

    std::size_t changedPeaks = 0;
    for (const std::size_t index : peaks) changedPeaks += picture.cells[picture.guard + index] != kPeak;
    std::size_t foreign = 0; // changed cells that are no map pixel inside the picture
    std::string first;
    for (std::size_t n = 0; n < before.cells.size(); ++n)
    {
        if (before.cells[n] == picture.cells[n]) continue;
        const long long index = static_cast<long long>(n) - static_cast<long long>(picture.guard);
        if (picture.holds(index) && own[static_cast<std::size_t>(index)]) continue;
        if (foreign++ < 5) first += " index=" + std::to_string(index);
    }
    std::printf("PIXEL_MAP_OUTSIDE row=shipped map_pixels=%llu peaks=%llu changed_peaks=%llu foreign_changes=%llu peak_7_4=%d%s\n",
                static_cast<unsigned long long>(loaded.map.count), static_cast<unsigned long long>(peaks.size()),
                static_cast<unsigned long long>(changedPeaks), static_cast<unsigned long long>(foreign), picture.at(7, 4),
                first.c_str());
    std::fflush(stdout);
    ASSERT_EQ(std::string(), first);
    ASSERT_EQ(kPeak, picture.at(7, 4));
}

// A control: these outside pixels changed nothing before the repair either.
TEST(PixelMapOutsidePicture, OutsidePixelsInTheOtherRowsChangeNothing)
{
    std::vector<int> innerRows;
    for (int y = 4; y <= kH - 4; ++y) innerRows.push_back(y);
    std::vector<int> columns;
    for (int x = -5; x <= kW + 7; ++x) columns.push_back(x);

    std::vector<Place> places = everyPairOf({ kW, kW + 7, -1, -5 }, innerRows);
    const std::vector<Place> aboveAndBelow = everyPairOf(columns, { -3, -1, kH, kH + 2 });
    places.insert(places.end(), aboveAndBelow.begin(), aboveAndBelow.end());
    requireNothingChanges("other", places);
}

// A control: every pixel of the picture is still corrected, the first and the last column and row included.
TEST(PixelMapOutsidePicture, EveryPixelInsideThePictureIsCorrected)
{
    const Luts luts;
    std::string failures;
    for (const Combination & c : kCombinations)
    {
        for (int y = 0; y < kH; ++y)
        {
            for (int x = 0; x < kW; ++x)
            {
                Picture expected(kW, kH);
                // The pixel 0, 0 is not corrected: the edge branch asks for an index above 0. This pins what the code does
                // today; it is not a wish.
                if (x == 0 && y == 0) expected.peakAt(0);
                Picture picture(kW, kH);
                picture.peakAt(picture.indexOf(x, y));
                correct(c, { mapPixel(x, y) }, picture, kPanX, kPanY, luts);
                const std::string cells = changedCells(expected, picture);
                if (!cells.empty()) failures += "\n  " + c.text() + " x=" + std::to_string(x) + " y=" + std::to_string(y) + cells;
            }
        }
    }
    ASSERT_EQ(std::string(), failures);
}
