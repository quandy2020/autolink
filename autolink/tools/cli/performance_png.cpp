/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *****************************************************************************/

#include "autolink/tools/cli/performance_png.hpp"

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace autolink {
namespace tools {
namespace {

#include "performance_font.inc"

struct Rgb {
    uint8_t r, g, b;
};

constexpr Rgb kPage{0xf6, 0xf8, 0xfa};
constexpr Rgb kCard{0xff, 0xff, 0xff};
constexpr Rgb kLine{0xd0, 0xd7, 0xde};
constexpr Rgb kGrid{0xea, 0xee, 0xf2};
constexpr Rgb kInk{0x1f, 0x23, 0x28};
constexpr Rgb kMuted{0x65, 0x6d, 0x76};
constexpr Rgb kAccent{0x09, 0x69, 0xda};
constexpr Rgb kFill{0xdd, 0xf4, 0xff};

constexpr int kCols = 3;
constexpr int kChartW = 440;
constexpr int kChartH = 188;
constexpr int kGap = 14;
constexpr int kMargin = 18;
constexpr int kHeader = 28;

struct Image {
    int w = 0;
    int h = 0;
    std::vector<uint8_t> px;

    Image(int width, int height, Rgb color)
        : w(width), h(height), px(static_cast<std::size_t>(width * height * 3)) {
        Fill(color);
    }

    void Fill(Rgb c) {
        for (std::size_t i = 0; i < px.size(); i += 3) {
            px[i] = c.r;
            px[i + 1] = c.g;
            px[i + 2] = c.b;
        }
    }

    void Set(int x, int y, Rgb c) {
        if (x < 0 || y < 0 || x >= w || y >= h) {
            return;
        }
        const std::size_t i = static_cast<std::size_t>((y * w + x) * 3);
        px[i] = c.r;
        px[i + 1] = c.g;
        px[i + 2] = c.b;
    }

    void Rect(int x, int y, int rw, int rh, Rgb c) {
        for (int yy = y; yy < y + rh; ++yy) {
            for (int xx = x; xx < x + rw; ++xx) {
                Set(xx, yy, c);
            }
        }
    }

    void HLine(int x, int y, int rw, Rgb c) {
        for (int i = 0; i < rw; ++i) {
            Set(x + i, y, c);
        }
    }

    void VLine(int x, int y, int rh, Rgb c) {
        for (int i = 0; i < rh; ++i) {
            Set(x, y + i, c);
        }
    }

    void Line(int x0, int y0, int x1, int y1, Rgb c) {
        int dx = std::abs(x1 - x0);
        int dy = -std::abs(y1 - y0);
        int sx = x0 < x1 ? 1 : -1;
        int sy = y0 < y1 ? 1 : -1;
        int err = dx + dy;
        while (true) {
            Set(x0, y0, c);
            Set(x0, y0 + 1, c);
            if (x0 == x1 && y0 == y1) {
                break;
            }
            const int e2 = 2 * err;
            if (e2 >= dy) {
                err += dy;
                x0 += sx;
            }
            if (e2 <= dx) {
                err += dx;
                y0 += sy;
            }
        }
    }

    int Text(int x, int y, const std::string& text, Rgb c, int max_x) {
        int pen = x;
        for (unsigned char ch : text) {
            if (pen + kFontW > max_x) {
                break;
            }
            if (ch < 32 || ch > 126) {
                ch = '?';
            }
            const uint16_t* glyph = kFont[ch - 32];
            for (int row = 0; row < kFontH; ++row) {
                const uint16_t bits = glyph[row];
                for (int col = 0; col < kFontW; ++col) {
                    if (bits & (1u << (kFontW - 1 - col))) {
                        Set(pen + col, y + row, c);
                    }
                }
            }
            pen += kFontW;
        }
        return pen - x;
    }
};

void Be32(std::ostream& out, uint32_t v) {
    const unsigned char b[4] = {
        static_cast<unsigned char>((v >> 24) & 0xff),
        static_cast<unsigned char>((v >> 16) & 0xff),
        static_cast<unsigned char>((v >> 8) & 0xff),
        static_cast<unsigned char>(v & 0xff),
    };
    out.write(reinterpret_cast<const char*>(b), 4);
}

void Chunk(std::ostream& out, const char type[4], const uint8_t* data, std::size_t n) {
    Be32(out, static_cast<uint32_t>(n));
    out.write(type, 4);
    if (n > 0) {
        out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(n));
    }
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, reinterpret_cast<const Bytef*>(type), 4);
    if (n > 0) {
        crc = crc32(crc, data, static_cast<uInt>(n));
    }
    Be32(out, static_cast<uint32_t>(crc));
}

bool EncodePng(const std::string& path, const Image& image) {
    const std::size_t stride = static_cast<std::size_t>(image.w * 3 + 1);
    std::vector<uint8_t> raw(stride * static_cast<std::size_t>(image.h));
    for (int y = 0; y < image.h; ++y) {
        const std::size_t row = stride * static_cast<std::size_t>(y);
        raw[row] = 0;
        std::copy_n(image.px.begin() + static_cast<std::ptrdiff_t>(y * image.w * 3),
                    image.w * 3, raw.begin() + static_cast<std::ptrdiff_t>(row + 1));
    }
    uLongf bound = compressBound(static_cast<uLong>(raw.size()));
    std::vector<uint8_t> z(bound);
    if (compress2(z.data(), &bound, raw.data(), static_cast<uLong>(raw.size()),
                  Z_BEST_SPEED) != Z_OK) {
        return false;
    }
    z.resize(bound);

    uint8_t ihdr[13] = {};
    auto put = [](uint8_t* p, uint32_t v) {
        p[0] = static_cast<uint8_t>((v >> 24) & 0xff);
        p[1] = static_cast<uint8_t>((v >> 16) & 0xff);
        p[2] = static_cast<uint8_t>((v >> 8) & 0xff);
        p[3] = static_cast<uint8_t>(v & 0xff);
    };
    put(ihdr, static_cast<uint32_t>(image.w));
    put(ihdr + 4, static_cast<uint32_t>(image.h));
    ihdr[8] = 8;
    ihdr[9] = 2;

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    static const unsigned char sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    out.write(reinterpret_cast<const char*>(sig), 8);
    Chunk(out, "IHDR", ihdr, sizeof(ihdr));
    Chunk(out, "IDAT", z.data(), z.size());
    Chunk(out, "IEND", nullptr, 0);
    return static_cast<bool>(out);
}

std::string Fmt(double v) {
    std::ostringstream out;
    out.setf(std::ios::fixed);
    const double a = std::abs(v);
    const double sign = v < 0.0 ? -1.0 : 1.0;
    if (a >= 1.0e9) {
        out.precision(2);
        out << sign * (a / 1.0e9) << "G";
    } else if (a >= 1.0e6) {
        out.precision(2);
        out << sign * (a / 1.0e6) << "M";
    } else if (a >= 1.0e4) {
        out.precision(1);
        out << sign * (a / 1.0e3) << "k";
    } else if (a >= 100.0) {
        out.precision(0);
        out << v;
    } else if (a >= 10.0) {
        out.precision(1);
        out << v;
    } else {
        out.precision(2);
        out << v;
    }
    return out.str();
}

bool PercentScale(const std::string& title) {
    return title.find('%') != std::string::npos;
}

void DrawChart(Image& im, int x, int y, const PerfChart& chart) {
    im.Rect(x, y, kChartW, kChartH, kCard);
    im.HLine(x, y, kChartW, kLine);
    im.HLine(x, y + kChartH - 1, kChartW, kLine);
    im.VLine(x, y, kChartH, kLine);
    im.VLine(x + kChartW - 1, y, kChartH, kLine);

    im.Text(x + 10, y + 6, chart.title, kInk, x + kChartW - 8);

    const int plot_x = x + 64;
    const int plot_y = y + 30;
    const int plot_w = kChartW - 76;
    const int plot_h = kChartH - 42;
    const int base = plot_y + plot_h - 1;

    double ymax = 0.0;
    for (double v : chart.values) {
        ymax = std::max(ymax, v);
    }
    if (PercentScale(chart.title) && ymax <= 100.0) {
        ymax = 100.0;
    } else if (ymax <= 0.0) {
        ymax = 1.0;
    } else {
        ymax *= 1.15;
    }

    for (int g = 0; g <= 4; ++g) {
        const int gy = base - (plot_h - 1) * g / 4;
        im.HLine(plot_x, gy, plot_w, kGrid);
    }
    im.Text(x + 8, plot_y - 2, Fmt(ymax), kMuted, plot_x - 2);
    im.Text(x + 8, base - kFontH + 2, "0", kMuted, plot_x - 2);

    const int n = static_cast<int>(chart.values.size());
    if (n == 0) {
        return;
    }
    auto X = [&](int i) {
        if (n == 1) {
            return plot_x + plot_w / 2;
        }
        return plot_x + i * (plot_w - 1) / (n - 1);
    };
    auto Y = [&](double v) {
        const double t = std::min(std::max(v, 0.0), ymax) / ymax;
        return base - static_cast<int>(std::lround(t * (plot_h - 1)));
    };

    for (int i = 0; i < n - 1; ++i) {
        const int x0 = X(i);
        const int x1 = X(i + 1);
        const double v0 = chart.values[static_cast<std::size_t>(i)];
        const double v1 = chart.values[static_cast<std::size_t>(i + 1)];
        const int span = std::max(1, x1 - x0);
        for (int sx = x0; sx <= x1; ++sx) {
            const double t = static_cast<double>(sx - x0) / span;
            const int yy = Y(v0 + (v1 - v0) * t);
            for (int fy = yy; fy <= base; ++fy) {
                im.Set(sx, fy, kFill);
            }
        }
    }
    if (n == 1) {
        const int xx = X(0);
        const int yy = Y(chart.values[0]);
        for (int fy = yy; fy <= base; ++fy) {
            im.Set(xx, fy, kFill);
        }
    }
    for (int i = 0; i < n - 1; ++i) {
        im.Line(X(i), Y(chart.values[static_cast<std::size_t>(i)]), X(i + 1),
                Y(chart.values[static_cast<std::size_t>(i + 1)]), kAccent);
    }
    if (n == 1) {
        const int xx = X(0);
        const int yy = Y(chart.values[0]);
        im.Rect(xx - 2, yy - 2, 5, 5, kAccent);
    }
    if (!chart.values.empty()) {
        const std::string last = Fmt(chart.values.back());
        const int tw = static_cast<int>(last.size()) * kFontW;
        im.Text(plot_x + plot_w - tw - 4, plot_y + 2, last, kAccent, plot_x + plot_w - 2);
    }
}

}  // namespace

bool WritePerformancePng(const std::string& path,
                         const std::vector<PerfChartSection>& sections) {
    int rows = 0;
    int used = 0;
    for (const auto& section : sections) {
        if (section.charts.empty()) {
            continue;
        }
        ++used;
        rows += static_cast<int>((section.charts.size() + kCols - 1) / kCols);
    }
    if (used == 0) {
        return false;
    }
    const int width = kMargin * 2 + kCols * kChartW + (kCols - 1) * kGap;
    const int height = kMargin + used * kHeader + rows * (kChartH + kGap) + kMargin;
    Image image(width, height, kPage);

    int y = kMargin;
    for (const auto& section : sections) {
        if (section.charts.empty()) {
            continue;
        }
        image.Text(kMargin, y, section.name, kInk, width - kMargin);
        y += kHeader;
        for (std::size_t i = 0; i < section.charts.size(); ++i) {
            const int col = static_cast<int>(i % kCols);
            const int row = static_cast<int>(i / kCols);
            const int x = kMargin + col * (kChartW + kGap);
            const int cy = y + row * (kChartH + kGap);
            DrawChart(image, x, cy, section.charts[i]);
        }
        const int section_rows =
            static_cast<int>((section.charts.size() + kCols - 1) / kCols);
        y += section_rows * (kChartH + kGap);
    }
    return EncodePng(path, image);
}

}  // namespace tools
}  // namespace autolink
