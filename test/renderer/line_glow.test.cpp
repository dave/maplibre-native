#include <mln/test/util.hpp>
#include <mln/test/stub_file_source.hpp>
#include <mln/test/stub_map_observer.hpp>
#include <mln/test/map_adapter.hpp>

#include <mln/gfx/backend_scope.hpp>
#include <mln/gfx/headless_frontend.hpp>
#include <mln/map/map_options.hpp>
#include <mln/renderer/renderer.hpp>
#include <mln/style/style.hpp>
#include <mln/util/run_loop.hpp>
#include <mln/util/timer.hpp>

#if MLN_RENDER_BACKEND_METAL
#include <mln/gfx/command_encoder.hpp>
#include <mln/gfx/context.hpp>
#include <mln/gfx/offscreen_texture.hpp>
#include <mln/mtl/render_pass.hpp>
#include <mln/mtl/renderable_resource.hpp>
#include <mln/shaders/shader_source.hpp>
#endif

#include <protozero/pbf_writer.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>
#include <numbers>
#include <stdexcept>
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

#if MLN_RENDER_BACKEND_METAL
TEST(LineGlow, ExteriorMetalPassCanRecoverFromAMissingCommandBuffer) {
    class MissingCommandBuffer final : public mtl::RenderableResource {
    public:
        explicit MissingCommandBuffer(const mtl::RenderableResource& resource)
            : backing(resource) {}

        void bind() override {}
        const mtl::RendererBackend& getBackend() const override { return backing.getBackend(); }
        const mtl::MTLCommandBufferPtr& getCommandBuffer() const override { return missing; }
        mtl::MTLBlitPassDescriptorPtr getUploadPassDescriptor() const override { return {}; }
        const mtl::MTLRenderPassDescriptorPtr& getRenderPassDescriptor() const override { return noPass; }

    private:
        const mtl::RenderableResource& backing;
        const mtl::MTLCommandBufferPtr missing;
        const mtl::MTLRenderPassDescriptorPtr noPass;
    };

    class UnavailableTarget final : public gfx::Renderable {
    public:
        explicit UnavailableTarget(const gfx::OffscreenTexture& target)
            : gfx::Renderable(target.getSize(),
                              std::make_unique<MissingCommandBuffer>(target.getResource<mtl::RenderableResource>())) {}
    };

    util::RunLoop loop;
    HeadlessFrontend frontend({32, 32}, 1.f);
    auto& backend = *frontend.getBackend();
    gfx::BackendScope scope{backend};
    auto& context = backend.getContext();
    auto encoder = context.createCommandEncoder();
    auto target = context.createOffscreenTexture({32, 32}, gfx::TextureChannelDataType::UnsignedByte);
    ASSERT_TRUE(target);
    UnavailableTarget unavailable(*target);

    const auto descriptor = [](gfx::Renderable& renderable) {
        return gfx::RenderPassDescriptor{
            .renderable = renderable, .clearColor = Color{0.f, 0.f, 0.f, 0.f}, .recoverable = true};
    };
    EXPECT_THROW(encoder->createRenderPass("unavailable exterior target", descriptor(unavailable)), std::runtime_error);
    {
        auto pass = encoder->createRenderPass("exterior target retry", descriptor(*target));
        ASSERT_TRUE(static_cast<mtl::RenderPass&>(*pass).getMetalEncoder());
    }
    encoder->present(*target);
}
#endif

TEST(LineGlow, OutsideReleasesTargetsWhenSelectionClearsOrLayerHides) {
    util::RunLoop loop;
    constexpr float pixelRatio = 2.f;
    HeadlessFrontend frontend({128, 128}, pixelRatio);
    StubMapObserver observer;
    MapAdapter map(frontend,
                   observer,
                   std::make_shared<StubFileSource>(),
                   MapOptions().withMapMode(MapMode::Static).withSize(frontend.getSize()).withPixelRatio(pixelRatio));

    const std::string areaSource = R"({"type": "geojson",
      "data": {"type": "Feature", "properties": {}, "geometry": {"type": "Polygon",
                "coordinates": [[[-2,-2],[2,-2],[2,2],[-2,2],[-2,-2]]]}}})";
    map.getStyle().loadJSON(R"({"version": 8, "sources": {"first": )" + areaSource + R"(, "second": )" + areaSource +
                            R"(}, "layers": [
      {"id": "background", "type": "background", "paint": {"background-color": "#000000"}},
      {"id": "first", "type": "line", "source": "first", "filter": ["has", "selected"],
       "layout": {"line-glow-outside": true},
       "paint": {"line-color": "#ffffff", "line-width": 12, "line-glow-radius": 5}},
      {"id": "second", "type": "line", "source": "second", "filter": ["has", "selected"],
       "layout": {"line-glow-outside": true},
       "paint": {"line-color": "#ffffff", "line-width": 12, "line-glow-radius": 5}}
    ]})");
    map.jumpTo(CameraOptions().withCenter(LatLng{0, 0}).withZoom(4));

    auto* first = map.getStyle().getLayer("first");
    auto* second = map.getStyle().getLayer("second");
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    const auto noMatch = first->getFilter();

    const auto baseline = frontend.render(map);
    EXPECT_EQ(columnBrightness(baseline.image), 0u);

    first->setFilter(style::Filter{});
    second->setFilter(style::Filter{});
    const auto both = frontend.render(map);
    EXPECT_GT(columnBrightness(both.image), 0u);
    EXPECT_EQ(both.stats.numFrameBuffers, baseline.stats.numFrameBuffers + 8);

    first->setFilter(noMatch);
    const auto one = frontend.render(map);
    EXPECT_GT(columnBrightness(one.image), 0u);
    EXPECT_EQ(one.stats.numFrameBuffers, baseline.stats.numFrameBuffers + 4);

    second->setVisibility(style::VisibilityType::None);
    const auto hidden = frontend.render(map);
    EXPECT_EQ(columnBrightness(hidden.image), 0u);
    EXPECT_EQ(hidden.stats.numFrameBuffers, baseline.stats.numFrameBuffers);

    second->setVisibility(style::VisibilityType::Visible);
    const auto visible = frontend.render(map);
    EXPECT_GT(columnBrightness(visible.image), 0u);
    EXPECT_EQ(visible.stats.numFrameBuffers, baseline.stats.numFrameBuffers + 4);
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
#if MLN_RENDER_BACKEND_METAL
    // Fail the first clipping-shader setup, which belongs to the coverage target.
    // The other targets must not sample a texture that this frame never produced.
    bool failedClipSetup = false;
    observer.onPreCompileShaderCallback = [&](shaders::BuiltIn shader, gfx::Backend::Type, const std::string&) {
        if (shader == shaders::BuiltIn::ClippingMaskProgram && !failedClipSetup) {
            failedClipSetup = true;
            throw std::bad_alloc{};
        }
    };
    const auto suppressed = render(R"({"line-glow-outside": true})", 5.f);
    EXPECT_TRUE(failedClipSetup);
    EXPECT_EQ(std::memcmp(suppressed.data.get(), baseline.data.get(), baseline.bytes()), 0);
    observer.onPreCompileShaderCallback = {};
    const auto outside = frontend.render(map).image;
#else
    const auto outside = render(R"({"line-glow-outside": true})", 5.f);
#endif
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

namespace {

std::string rectangleTile(
    const char* marker, bool selected, uint32_t left, uint32_t top, uint32_t width, uint32_t height) {
    // Vector tile with a single clockwise rectangle and two attributes.
    const std::array<uint32_t, 11> geometry{
        9, 2 * left, 2 * top, 26, 2 * width, 0, 0, 2 * height, 2 * width - 1, 0, 15};
    const std::array<uint32_t, 4> tags{0, 0, 1, 1};
    std::string feature;
    protozero::pbf_writer featureWriter{feature};
    featureWriter.add_packed_uint32(2, tags.begin(), tags.end());
    featureWriter.add_uint32(3, 3);
    featureWriter.add_packed_uint32(4, geometry.begin(), geometry.end());

    std::string selection;
    protozero::pbf_writer{selection}.add_bool(7, selected);
    std::string mark;
    protozero::pbf_writer{mark}.add_string(1, marker);
    std::string layer;
    protozero::pbf_writer layerWriter{layer};
    layerWriter.add_string(1, "areas");
    layerWriter.add_message(2, feature);
    layerWriter.add_string(3, "selected");
    layerWriter.add_string(3, "marker");
    layerWriter.add_message(4, selection);
    layerWriter.add_message(4, mark);
    layerWriter.add_uint32(5, 4096);
    layerWriter.add_uint32(15, 2);
    std::string tile;
    protozero::pbf_writer{tile}.add_message(3, layer);
    return tile;
}

LatLng parentTilePoint(float x, float y) {
    constexpr double pi = std::numbers::pi;
    return {std::atan(std::sinh(pi * (1.0 - y / 2048.0))) * 180.0 / pi, x * 360.0 / 4096.0 - 180.0};
}

} // namespace

TEST(LineGlow, OutsideUsesOnlyTheDisplayedTileAtMixedZoomAndAfterResize) {
    util::RunLoop loop;
    constexpr float ratio = 2.f;
    HeadlessFrontend frontend({256, 256}, ratio);
    StubMapObserver observer;
    auto source = std::make_shared<StubFileSource>();
    const auto parent = std::make_shared<std::string>(rectangleTile("parent", true, 1450, 1600, 1220, 340));
    const auto emptySelected = std::make_shared<std::string>(rectangleTile("other", false, 3300, 3380, 440, 220));
    const auto fine = std::make_shared<std::string>(rectangleTile("fine", true, 104, 3400, 600, 320));
    bool allowFine = false;
    bool westRequested = false;
    bool eastRequested = false;
    source->tileResponse = [&](const Resource& resource) -> std::optional<Response> {
        const auto& tile = *resource.tileData;
        Response response;
        if (tile.z == 0) {
            response.data = parent;
        } else if (tile.z == 1 && tile.y == 0 && tile.x == 0) {
            westRequested = true;
            response.data = emptySelected;
        } else if (tile.z == 1 && tile.y == 0 && tile.x == 1) {
            eastRequested = true;
            if (!allowFine) return std::nullopt;
            response.data = fine;
        } else {
            // Keep a sibling missing so that the z0 tile remains in the render cover.
            return std::nullopt;
        }
        return response;
    };
    MapAdapter map(frontend,
                   observer,
                   source,
                   MapOptions().withMapMode(MapMode::Continuous).withSize(frontend.getSize()).withPixelRatio(ratio));
    map.getStyle().loadJSON(R"({
      "version": 8,
      "sources": {"item": {"type": "vector", "tiles": ["fixture://{z}/{x}/{y}"], "maxzoom": 1}},
      "layers": [
        {"id": "background", "type": "background", "paint": {"background-color": "#102030"}},
        {"id": "witness", "type": "fill", "source": "item", "source-layer": "areas",
         "paint": {"fill-antialias": false,
                   "fill-color": ["case", ["==", ["get", "selected"], true], "#286044", "#1230dc"]}},
        {"id": "glow", "type": "line", "source": "item", "source-layer": "areas",
         "filter": ["==", ["get", "selected"], true],
         "layout": {"line-glow-outside": true},
         "paint": {"line-color": "#ffffff", "line-width": 15, "line-glow-radius": 5}}
      ]
    })");
    const auto hasWitness = [&](LatLng point, const char* marker) {
        const RenderedQueryOptions options{{{"witness"}}, {}};
        const auto features = frontend.getRenderer()->queryRenderedFeatures(map.pixelForLatLng(point), options);
        return std::any_of(features.begin(), features.end(), [&](const Feature& feature) {
            const auto value = feature.properties.find("marker");
            return value != feature.properties.end() && value->second == Value(std::string(marker));
        });
    };
    const auto awaitFrame = [&](const auto& condition) {
        using namespace std::chrono_literals;
        std::optional<bool> ready;
        const auto complete = [&](bool success) {
            if (ready.has_value()) return;
            ready = success;
            loop.stop();
        };
        util::Timer timeout;
        timeout.start(5s, mln::Duration::zero(), [&] { complete(false); });
        observer.didFinishRenderingFrameCallback = [&](MapObserver::RenderFrameStatus) {
            if (!ready.has_value() && condition()) {
                complete(true);
            }
        };
        // A stop from another render task must not finish this stage.
        while (!ready.has_value()) {
            loop.run();
        }
        observer.didFinishRenderingFrameCallback = {};
        return *ready;
    };
    const auto image = [&] {
        gfx::BackendScope scope{*frontend.getBackend()};
        return frontend.readStillImage();
    };
    const auto channel = [&](const PremultipliedImage& frame, LatLng point, std::size_t component = 0) {
        const auto xy = map.pixelForLatLng(point);
        const auto x = static_cast<uint32_t>(xy.x * ratio);
        const auto y = static_cast<uint32_t>(xy.y * ratio);
        return frame.data[(y * frame.size.width + x) * 4 + component];
    };

    const auto parentInside = parentTilePoint(2250, 1640);
    const auto siblingExterior = parentTilePoint(2250, 1580);
    const auto staleExterior = parentTilePoint(1900, 1580);
    const auto otherInside = parentTilePoint(1750, 1750);
    const auto fineExterior = parentTilePoint(2250, 1680);
    const auto fineInterior = parentTilePoint(2250, 1720);

    map.jumpTo(CameraOptions().withCenter(LatLng{0, 0}).withZoom(0));
    ASSERT_TRUE(awaitFrame([&] { return hasWitness(parentInside, "parent"); }));
    EXPECT_GT(channel(image(), staleExterior), 0x10u);

    map.jumpTo(CameraOptions().withCenter(LatLng{0, 0}).withZoom(1));
    ASSERT_TRUE(awaitFrame([&] {
        return eastRequested && hasWitness(otherInside, "other") && hasWitness(parentInside, "parent");
    })) << "west requested="
        << westRequested << ", east requested=" << eastRequested
        << ", west child witness=" << hasWitness(otherInside, "other")
        << ", east parent witness=" << hasWitness(parentInside, "parent");
    const auto mixed = image();
    EXPECT_EQ(channel(mixed, otherInside, 2), 0xdcu);
    EXPECT_GT(channel(mixed, siblingExterior), 0x10u);
    EXPECT_EQ(channel(mixed, staleExterior), 0x10u);

    allowFine = true;
    ASSERT_TRUE(awaitFrame([&] { return hasWitness(fineInterior, "fine"); }));
    const auto adjusted = image();
    EXPECT_GT(channel(adjusted, fineExterior), 0x10u);
    EXPECT_EQ(channel(adjusted, fineInterior), 0x28u);
    EXPECT_EQ(channel(adjusted, staleExterior), 0x10u);

    const mln::Size resized{300, 288};
    frontend.setSize(resized);
    map.setSize(resized);
    ASSERT_TRUE(awaitFrame([&] { return hasWitness(fineInterior, "fine"); }));
    const auto afterResize = image();
    EXPECT_EQ(afterResize.size, mln::Size(600, 576));
    EXPECT_GT(channel(afterResize, fineExterior), 0x10u);
    EXPECT_EQ(channel(afterResize, fineInterior), 0x28u);
}
