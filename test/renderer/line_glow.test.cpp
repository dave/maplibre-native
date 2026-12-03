#include <mln/test/util.hpp>
#include <mln/test/stub_file_source.hpp>
#include <mln/test/stub_map_observer.hpp>
#include <mln/test/map_adapter.hpp>

#include <mln/gfx/headless_frontend.hpp>
#include <mln/map/map_options.hpp>
#include <mln/style/style.hpp>
#include <mln/util/run_loop.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

using namespace mln;

namespace {

// A thin white glow on a horizontal line, on black. Viatrail selection glow (line-glow-radius).
const std::string glowStyle = R"({
  "version": 8,
  "sources": {
    "route": {
      "type": "geojson",
      "data": {"type": "Feature", "properties": {},
               "geometry": {"type": "LineString", "coordinates": [[-20, 1], [20, 1]]}}
    }
  },
  "layers": [
    {"id": "background", "type": "background", "paint": {"background-color": "#000000"}},
    {"id": "glow", "type": "line", "source": "route",
     "layout": {"line-cap": "round", "line-join": "round"},
     "paint": {"line-color": "#ffffff", "line-width": 15, "line-opacity": 1, "line-glow-radius": 5}}
  ]
})";

// The sum of one channel down the column at a quarter of the width: the glow's total brightness there.
uint64_t columnBrightness(const PremultipliedImage& image) {
    const auto x = image.size.width / 4;
    uint64_t sum = 0;
    for (uint32_t y = 0; y < image.size.height; ++y) {
        sum += image.data[(y * image.size.width + x) * 4];
    }
    return sum;
}

} // namespace

// Panning by sub-pixel steps must not make a thin glow shimmer. The glow is blurred in an offscreen image
// smaller than the screen; when that image was too coarse for the blur, the line landed on different
// texels as the map moved, and the glow's brightness jumped by about 25% from frame to frame.
TEST(LineGlow, SubpixelPanKeepsBrightnessSteady) {
    util::RunLoop loop;
    const float pixelRatio = 3;
    HeadlessFrontend frontend({256, 256}, pixelRatio);
    StubMapObserver observer;
    MapAdapter map(frontend,
                   observer,
                   std::make_shared<StubFileSource>(),
                   MapOptions().withMapMode(MapMode::Static).withSize(frontend.getSize()).withPixelRatio(pixelRatio));
    map.getStyle().loadJSON(glowStyle);

    // One screen point at zoom 4 is 360 / 4096 degrees; step by eighths of it.
    const double degreesPerPoint = 360.0 / 4096.0;
    std::vector<uint64_t> brightness;
    for (int step = 0; step < 8; ++step) {
        map.jumpTo(CameraOptions().withCenter(LatLng{degreesPerPoint * step / 8.0, 0}).withZoom(4));
        brightness.push_back(columnBrightness(frontend.render(map).image));
    }

    const auto [low, high] = std::minmax_element(brightness.begin(), brightness.end());
    ASSERT_GT(*low, 0u) << "the glow drew nothing";
    const double spread = static_cast<double>(*high - *low) / static_cast<double>(*high);
    EXPECT_LT(spread, 0.06) << "glow brightness varies by " << spread * 100 << "% across sub-pixel pans";
}

TEST(LineGlow, OutsideKeepsPolygonInteriorClearIncludingAtConcaveEdge) {
    util::RunLoop loop;
    constexpr float pixelRatio = 2.f;
    HeadlessFrontend frontend({512, 512}, pixelRatio);
    StubMapObserver observer;
    MapAdapter map(frontend,
                   observer,
                   std::make_shared<StubFileSource>(),
                   MapOptions().withMapMode(MapMode::Static).withSize(frontend.getSize()).withPixelRatio(pixelRatio));
    const std::string base = R"({
      "version": 8,
      "sources": {
        "area": {
          "type": "geojson",
          "data": {"type": "Feature", "properties": {}, "geometry": {
             "type": "Polygon",
             "coordinates": [
                [[-5,-5],[5,-5],[5,5],[0,5],[0,2],[-2,2],[-2,5],[-5,5],[-5,-5]],
                [[1,-1],[1,1],[3,1],[3,-1],[1,-1]]
             ]
          }}
        }
      },
      "layers": [
        {"id": "background", "type": "background", "paint": {"background-color": "#102030"}}
      ]
    })";
    const auto render = [&](const char* layout, float radius) {
        std::string style = base;
        const auto insertAt = style.rfind(']');
        style.insert(insertAt,
                     std::string(R"(, {"id": "glow", "type": "line", "source": "area", "layout": )") + layout +
                         R"(, "paint": {"line-color": "#ffffff", "line-width": 12, "line-opacity": )" +
                         (radius > 0.f ? "1" : "0") + R"(, "line-glow-radius": )" + std::to_string(radius) + "}}");
        map.getStyle().loadJSON(style);
        map.jumpTo(CameraOptions().withCenter(LatLng{0, 0}).withZoom(4));
        return frontend.render(map).image;
    };
    const auto channel = [&](const PremultipliedImage& image, LatLng point) {
        const auto position = map.pixelForLatLng(point);
        const auto x = static_cast<uint32_t>(position.x * pixelRatio);
        const auto y = static_cast<uint32_t>(position.y * pixelRatio);
        return image.data[(y * image.size.width + x) * 4];
    };
    const auto baseline = render("{}", 0.f);
    const auto centered = render("{}", 5.f);
    const auto outside = render(R"({"line-glow-outside": true})", 5.f);
    const LatLng interiorNearNotch{3.5, -2.25};
    const LatLng exteriorInNotch{3.5, -1.75};
    const LatLng interiorNearHole{0, 0.75};
    const LatLng exteriorInHole{0, 1.25};
    for (const auto& point : {interiorNearNotch, interiorNearHole}) {
        EXPECT_GT(channel(centered, point), channel(baseline, point));
        EXPECT_EQ(channel(outside, point), channel(baseline, point));
    }
    for (const auto& point : {exteriorInNotch, exteriorInHole}) {
        EXPECT_GT(channel(outside, point), channel(baseline, point));
    }
}
