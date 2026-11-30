#include <mln/test/util.hpp>
#include <mln/test/stub_file_source.hpp>
#include <mln/test/stub_map_observer.hpp>
#include <mln/test/map_adapter.hpp>

#include <mln/gfx/backend_scope.hpp>
#include <mln/gfx/headless_frontend.hpp>
#include <mln/map/map_options.hpp>
#include <mln/style/expression/dsl.hpp>
#include <mln/style/layers/line_layer.hpp>
#include <mln/style/conversion/json.hpp>
#include <mln/style/conversion/property_value.hpp>
#include <mln/style/style.hpp>
#include <mln/util/io.hpp>
#include <mln/util/run_loop.hpp>

#include <memory>
#include <string>

using namespace mln;
using namespace mln::style;

namespace {

// Two red lines whose colour comes from a feature property, on white.
const std::string paintStyle = R"({
  "version": 8,
  "sources": {
    "lines": {
      "type": "geojson",
      "data": {"type": "FeatureCollection", "features": [
        {"type": "Feature", "properties": {"id": 1, "c": "#ff0000"},
         "geometry": {"type": "LineString", "coordinates": [[-20, 5], [20, 5]]}},
        {"type": "Feature", "properties": {"id": 2, "c": "#ff0000"},
         "geometry": {"type": "LineString", "coordinates": [[-20, -5], [20, -5]]}}
      ]}
    }
  },
  "layers": [
    {"id": "background", "type": "background", "paint": {"background-color": "#ffffff"}},
    {"id": "line", "type": "line", "source": "lines",
     "paint": {"line-width": 8, "line-color": ["to-color", ["get", "c"]]}}
  ]
})";

// Pixels that are clearly not the white background.
size_t inkPixels(const PremultipliedImage& image) {
    size_t n = 0;
    for (size_t i = 0; i + 3 < image.bytes(); i += 4) {
        if (image.data[i + 1] < 200) { // green channel below the white background: a red or grey line
            ++n;
        }
    }
    return n;
}

// readStillImage needs the backend current (the GL backend asserts it; Metal does not).
PremultipliedImage stillImage(HeadlessFrontend& frontend) {
    gfx::BackendScope guard{*frontend.getBackend()};
    return frontend.readStillImage();
}

} // namespace

// A data-driven paint change (the app's select dim: a new "case" on line-color) must not leave a frame in
// which the layer draws nothing while its tiles re-lay out. One map change reaches the screen in one frame.
TEST(PaintChangeFrames, DataDrivenColorChangeNeverDropsTheLine) {
    util::RunLoop loop;
    HeadlessFrontend frontend({128, 128}, 1);
    StubMapObserver observer;
    MapAdapter map(frontend,
                   observer,
                   std::make_shared<StubFileSource>(),
                   MapOptions().withMapMode(MapMode::Continuous).withSize(frontend.getSize()));
    map.getStyle().loadJSON(paintStyle);
    map.jumpTo(CameraOptions().withCenter(LatLng{0, 0}).withZoom(2));

    // Run until the lines are drawn.
    size_t before = 0;
    for (int i = 0; i < 2000 && before == 0; ++i) {
        loop.runOnce();
        frontend.renderFrame();
        if (map.isFullyLoaded()) {
            before = inkPixels(stillImage(frontend));
        }
    }
    ASSERT_GT(before, 0u) << "the lines never drew";

    // Dim every line but id 1 to grey, as a select does.
    auto* layer = static_cast<LineLayer*>(map.getStyle().getLayer("line"));
    conversion::Error error;
    auto dim = conversion::convertJSON<PropertyValue<Color>>(
        R"(["case", ["==", ["get", "id"], 1], ["to-color", ["get", "c"]], "#808080"])", error, true, false);
    ASSERT_TRUE(dim) << error.message;
    layer->setLineColor(*dim);

    // Every frame from the change until the re-layout lands must still draw the lines.
    for (int frame = 0; frame < 60; ++frame) {
        loop.runOnce();
        frontend.renderFrame();
        const auto ink = inkPixels(stillImage(frontend));
        EXPECT_GT(ink, before / 2) << "frame " << frame << " after the paint change drew " << ink << " of " << before
                                   << " line pixels";
    }
}

namespace {

// The road layer of the Berlin render-test tiles, coloured from a data-driven expression, on white.
const std::string vectorStyle = R"({
  "version": 8,
  "sources": {
    "maplibre": {"type": "vector", "maxzoom": 14, "tiles": ["local://tiles/{z}-{x}-{y}.mvt"]}
  },
  "layers": [
    {"id": "background", "type": "background", "paint": {"background-color": "#ffffff"}},
    {"id": "line", "type": "line", "source": "maplibre", "source-layer": "road",
     "paint": {"line-width": 4, "line-color": ["case", ["has", "class"], "#ff0000", "#ff0000"]}}
  ]
})";

} // namespace

// The same on a vector tile source: the app's item tiles are vector tiles, which re-lay out on a worker.
TEST(PaintChangeFrames, DataDrivenColorChangeNeverDropsVectorTileLines) {
    util::RunLoop loop;
    HeadlessFrontend frontend({256, 256}, 1);
    StubMapObserver observer;
    auto fileSource = std::make_shared<StubFileSource>();
    fileSource->tileResponse = [](const Resource& resource) {
        Response response;
        const auto& tile = *resource.tileData;
        const auto data = util::readFile("metrics/integration/tiles/" + std::to_string(tile.z) + "-" +
                                         std::to_string(tile.x) + "-" + std::to_string(tile.y) + ".mvt");
        if (data) {
            response.data = std::make_shared<std::string>(*data);
        } else {
            response.noContent = true; // only the Berlin tiles exist
        }
        return response;
    };
    MapAdapter map(
        frontend, observer, fileSource, MapOptions().withMapMode(MapMode::Continuous).withSize(frontend.getSize()));
    map.getStyle().loadJSON(vectorStyle);
    map.jumpTo(CameraOptions().withCenter(LatLng{52.499167, 13.418056}).withZoom(14));

    size_t before = 0;
    for (int i = 0; i < 4000 && before == 0; ++i) {
        loop.runOnce();
        frontend.renderFrame();
        if (map.isFullyLoaded()) {
            before = inkPixels(stillImage(frontend));
        }
    }
    ASSERT_GT(before, 0u) << "the roads never drew";

    auto* layer = static_cast<LineLayer*>(map.getStyle().getLayer("line"));
    conversion::Error error;
    auto dim = conversion::convertJSON<PropertyValue<Color>>(
        R"(["case", ["==", ["get", "class"], "primary"], "#ff0000", "#808080"])", error, true, false);
    ASSERT_TRUE(dim) << error.message;
    layer->setLineColor(*dim);

    for (int frame = 0; frame < 60; ++frame) {
        loop.runOnce();
        frontend.renderFrame();
        const auto ink = inkPixels(stillImage(frontend));
        EXPECT_GT(ink, before / 2) << "frame " << frame << " after the paint change drew " << ink << " of " << before
                                   << " road pixels";
    }
}

namespace {

// Bands plus a "selected copy" layer drawn on top, as the app's item tiles have.
const std::string copyStyle = R"({
  "version": 8,
  "sources": {
    "maplibre": {"type": "vector", "maxzoom": 14, "tiles": ["local://tiles/{z}-{x}-{y}.mvt"]}
  },
  "layers": [
    {"id": "background", "type": "background", "paint": {"background-color": "#ffffff"}},
    {"id": "band", "type": "line", "source": "maplibre", "source-layer": "road",
     "paint": {"line-width": 4, "line-color": ["case", ["has", "class"], "#ff0000", "#ff0000"]}},
    {"id": "copy", "type": "line", "source": "maplibre", "source-layer": "road",
     "paint": {"line-width": 6, "line-color": "#0000ff", "line-opacity": 0}}
  ]
})";

} // namespace

// The app's select: the bands get a grey "case" on line-color and the selected copy's line-opacity turns
// from a constant 0 into a data-driven case, in one write; unselect undoes both. No frame may lose the bands.
TEST(PaintChangeFrames, SelectAndUnselectWritesNeverDropTheBands) {
    util::RunLoop loop;
    HeadlessFrontend frontend({256, 256}, 1);
    StubMapObserver observer;
    auto fileSource = std::make_shared<StubFileSource>();
    fileSource->tileResponse = [](const Resource& resource) {
        Response response;
        const auto& tile = *resource.tileData;
        const auto data = util::readFile("metrics/integration/tiles/" + std::to_string(tile.z) + "-" +
                                         std::to_string(tile.x) + "-" + std::to_string(tile.y) + ".mvt");
        if (data) {
            response.data = std::make_shared<std::string>(*data);
        } else {
            response.noContent = true;
        }
        return response;
    };
    MapAdapter map(
        frontend, observer, fileSource, MapOptions().withMapMode(MapMode::Continuous).withSize(frontend.getSize()));
    map.getStyle().loadJSON(copyStyle);
    map.jumpTo(CameraOptions().withCenter(LatLng{52.499167, 13.418056}).withZoom(14));

    size_t before = 0;
    for (int i = 0; i < 4000 && before == 0; ++i) {
        loop.runOnce();
        frontend.renderFrame();
        if (map.isFullyLoaded()) {
            before = inkPixels(stillImage(frontend));
        }
    }
    ASSERT_GT(before, 0u) << "the roads never drew";

    auto* band = static_cast<LineLayer*>(map.getStyle().getLayer("band"));
    auto* copy = static_cast<LineLayer*>(map.getStyle().getLayer("copy"));
    conversion::Error error;
    const auto dim = conversion::convertJSON<PropertyValue<Color>>(
        R"(["case", ["==", ["get", "class"], "primary"], "#ff0000", "#808080"])", error, true, false);
    const auto plain = conversion::convertJSON<PropertyValue<Color>>(
        R"(["case", ["has", "class"], "#ff0000", "#ff0000"])", error, true, false);
    const auto shown = conversion::convertJSON<PropertyValue<float>>(
        R"(["case", ["==", ["get", "class"], "primary"], 1, 0])", error, true, false);
    ASSERT_TRUE(dim && plain && shown) << error.message;

    for (int round = 0; round < 4; ++round) {
        const bool select = round % 2 == 0;
        band->setLineColor(select ? *dim : *plain);
        copy->setLineOpacity(select ? *shown : PropertyValue<float>(0.f));
        for (int frame = 0; frame < 40; ++frame) {
            loop.runOnce();
            frontend.renderFrame();
            const auto ink = inkPixels(stillImage(frontend));
            EXPECT_GT(ink, before / 2) << (select ? "select" : "unselect") << " frame " << frame << " drew " << ink
                                       << " of " << before << " road pixels";
        }
    }
}

// Several band layers with the same source, filter and layout share one bucket group (the first is its
// leader). The select dim rewrites every band's colour in one write; no frame may lose any of them.
TEST(PaintChangeFrames, SharedBucketGroupBandsNeverDrop) {
    util::RunLoop loop;
    HeadlessFrontend frontend({256, 256}, 1);
    StubMapObserver observer;
    auto fileSource = std::make_shared<StubFileSource>();
    fileSource->tileResponse = [](const Resource& resource) {
        Response response;
        const auto& tile = *resource.tileData;
        const auto data = util::readFile("metrics/integration/tiles/" + std::to_string(tile.z) + "-" +
                                         std::to_string(tile.x) + "-" + std::to_string(tile.y) + ".mvt");
        if (data) {
            response.data = std::make_shared<std::string>(*data);
        } else {
            response.noContent = true;
        }
        return response;
    };
    MapAdapter map(
        frontend, observer, fileSource, MapOptions().withMapMode(MapMode::Continuous).withSize(frontend.getSize()));
    std::string layers;
    for (int i = 0; i < 5; ++i) {
        layers += R"(,{"id": "band)" + std::to_string(i) +
                  R"(", "type": "line", "source": "maplibre", "source-layer": "road",)"
                  R"( "paint": {"line-width": )" +
                  std::to_string(6 - i) + R"(, "line-color": ["case", ["has", "class"], "#ff0000", "#ff0000"]}})";
    }
    map.getStyle().loadJSON(
        R"({"version": 8, "sources": {"maplibre": {"type": "vector", "maxzoom": 14,)"
        R"( "tiles": ["local://tiles/{z}-{x}-{y}.mvt"]}}, "layers": [{"id": "background", "type": "background",)"
        R"( "paint": {"background-color": "#ffffff"}})" +
        layers + "]}");
    map.jumpTo(CameraOptions().withCenter(LatLng{52.499167, 13.418056}).withZoom(14));

    size_t before = 0;
    for (int i = 0; i < 4000 && before == 0; ++i) {
        loop.runOnce();
        frontend.renderFrame();
        if (map.isFullyLoaded()) {
            before = inkPixels(stillImage(frontend));
        }
    }
    ASSERT_GT(before, 0u) << "the roads never drew";

    conversion::Error error;
    const auto dim = conversion::convertJSON<PropertyValue<Color>>(
        R"(["case", ["==", ["get", "class"], "primary"], "#ff0000", "#808080"])", error, true, false);
    const auto plain = conversion::convertJSON<PropertyValue<Color>>(
        R"(["case", ["has", "class"], "#ff0000", "#ff0000"])", error, true, false);
    ASSERT_TRUE(dim && plain) << error.message;

    for (int round = 0; round < 4; ++round) {
        const bool select = round % 2 == 0;
        for (int i = 0; i < 5; ++i) {
            static_cast<LineLayer*>(map.getStyle().getLayer("band" + std::to_string(i)))
                ->setLineColor(select ? *dim : *plain);
        }
        for (int frame = 0; frame < 40; ++frame) {
            loop.runOnce();
            frontend.renderFrame();
            const auto ink = inkPixels(stillImage(frontend));
            EXPECT_GT(ink, before / 2) << (select ? "select" : "unselect") << " frame " << frame << " drew " << ink
                                       << " of " << before << " road pixels";
        }
    }
}

// iOS writes the select dim and starts the camera move to the item in the same step. A data-driven paint
// change together with a camera jump to new tiles must still draw the lines on every frame: the tiles being
// replaced keep drawing until their successors are laid out.
TEST(PaintChangeFrames, DimWithCameraJumpNeverDropsVectorTileLines) {
    util::RunLoop loop;
    HeadlessFrontend frontend({256, 256}, 1);
    StubMapObserver observer;
    auto fileSource = std::make_shared<StubFileSource>();
    fileSource->tileResponse = [](const Resource& resource) {
        Response response;
        const auto& tile = *resource.tileData;
        const auto data = util::readFile("metrics/integration/tiles/" + std::to_string(tile.z) + "-" +
                                         std::to_string(tile.x) + "-" + std::to_string(tile.y) + ".mvt");
        if (data) {
            response.data = std::make_shared<std::string>(*data);
        } else {
            response.noContent = true;
        }
        return response;
    };
    MapAdapter map(
        frontend, observer, fileSource, MapOptions().withMapMode(MapMode::Continuous).withSize(frontend.getSize()));
    map.getStyle().loadJSON(vectorStyle);
    map.jumpTo(CameraOptions().withCenter(LatLng{52.499167, 13.418056}).withZoom(14));

    size_t before = 0;
    for (int i = 0; i < 4000 && before == 0; ++i) {
        loop.runOnce();
        frontend.renderFrame();
        if (map.isFullyLoaded()) {
            before = inkPixels(stillImage(frontend));
        }
    }
    ASSERT_GT(before, 0u) << "the roads never drew";

    auto* layer = static_cast<LineLayer*>(map.getStyle().getLayer("line"));
    conversion::Error error;
    const auto dim = conversion::convertJSON<PropertyValue<Color>>(
        R"(["case", ["==", ["get", "class"], "primary"], "#ff0000", "#808080"])", error, true, false);
    const auto plain = conversion::convertJSON<PropertyValue<Color>>(
        R"(["case", ["has", "class"], "#ff0000", "#ff0000"])", error, true, false);
    ASSERT_TRUE(dim && plain) << error.message;

    // Zoom in past the source's maxzoom: new (overscaled) tiles that must be laid out, as a select's
    // framing move brings in tiles of another zoom.
    const double zooms[] = {15.2, 14.0, 15.6, 14.4};
    for (int round = 0; round < 4; ++round) {
        const bool select = round % 2 == 0;
        layer->setLineColor(select ? *dim : *plain);
        map.jumpTo(CameraOptions().withCenter(LatLng{52.499167, 13.418056}).withZoom(zooms[round]));
        size_t settled = 0;
        for (int frame = 0; frame < 60; ++frame) {
            loop.runOnce();
            frontend.renderFrame();
            const auto ink = inkPixels(stillImage(frontend));
            settled = ink;
            EXPECT_GT(ink, 0u) << (select ? "select" : "unselect") << " at zoom " << zooms[round] << ", frame " << frame
                               << " drew no road at all";
        }
        EXPECT_GT(settled, 0u);
    }
}

TEST(PaintChangeFrames, DimDoesNotRefetchTiles) {
    util::RunLoop loop;
    HeadlessFrontend frontend({256, 256}, 1);
    StubMapObserver observer;
    auto fileSource = std::make_shared<StubFileSource>();
    int tileRequests = 0;
    fileSource->tileResponse = [&tileRequests](const Resource& resource) {
        ++tileRequests;
        Response response;
        const auto& tile = *resource.tileData;
        const auto data = util::readFile("metrics/integration/tiles/" + std::to_string(tile.z) + "-" +
                                         std::to_string(tile.x) + "-" + std::to_string(tile.y) + ".mvt");
        if (data) {
            response.data = std::make_shared<std::string>(*data);
        } else {
            response.noContent = true;
        }
        return response;
    };
    MapAdapter map(
        frontend, observer, fileSource, MapOptions().withMapMode(MapMode::Continuous).withSize(frontend.getSize()));
    map.getStyle().loadJSON(vectorStyle);
    map.jumpTo(CameraOptions().withCenter(LatLng{52.499167, 13.418056}).withZoom(14));

    size_t before = 0;
    for (int i = 0; i < 4000 && before == 0; ++i) {
        loop.runOnce();
        frontend.renderFrame();
        if (map.isFullyLoaded()) {
            before = inkPixels(stillImage(frontend));
        }
    }
    ASSERT_GT(before, 0u) << "the roads never drew";

    auto* layer = static_cast<LineLayer*>(map.getStyle().getLayer("line"));
    conversion::Error error;
    const auto dim = conversion::convertJSON<PropertyValue<Color>>(
        R"(["case", ["==", ["get", "class"], "primary"], "#ff0000", "#808080"])", error, true, false);
    const auto plain = conversion::convertJSON<PropertyValue<Color>>(
        R"(["case", ["has", "class"], "#ff0000", "#ff0000"])", error, true, false);
    ASSERT_TRUE(dim && plain) << error.message;

    // A paint change re-lays out the tiles from the data they already hold; it must not fetch them again.
    // (The app's item tiles come from its own async viatrail:// source, so a re-fetch would add a wait.)
    const int requestsBefore = tileRequests;
    for (int round = 0; round < 4; ++round) {
        layer->setLineColor(round % 2 == 0 ? *dim : *plain);
        for (int frame = 0; frame < 30; ++frame) {
            loop.runOnce();
            frontend.renderFrame();
        }
    }
    EXPECT_EQ(tileRequests, requestsBefore) << "a paint change fetched tiles again";
}
