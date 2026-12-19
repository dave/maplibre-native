#include <mln/test/util.hpp>
#include <mln/test/fake_file_source.hpp>
#include <mln/test/stub_tile_observer.hpp>
#include <mln/tile/geojson_tile.hpp>
#include <mln/geometry/feature_index.hpp>
#include <mln/tile/tile_loader_impl.hpp>

#include <mln/annotation/annotation_manager.hpp>
#include <mln/map/transform.hpp>
#include <mln/renderer/image_manager.hpp>
#include <mln/renderer/image_manager_observer.hpp>
#include <mln/renderer/tile_parameters.hpp>
#include <mln/style/layers/circle_layer.hpp>
#include <mln/style/layers/circle_layer_impl.hpp>
#include <mln/style/sources/geojson_source.hpp>
#include <mln/style/style.hpp>
#include <mln/text/glyph_manager.hpp>
#include <mln/util/run_loop.hpp>
#include <mln/gfx/dynamic_texture_atlas.hpp>
#include <mln/renderer/buckets/symbol_bucket.hpp>
#include <mln/renderer/tile_render_data.hpp>
#include <mln/style/image_impl.hpp>
#include <mln/style/layers/symbol_layer.hpp>
#include <mln/style/layers/symbol_layer_impl.hpp>
#include <mln/test/stub_file_source.hpp>
#include <mln/text/local_glyph_rasterizer.hpp>
#include <mln/util/io.hpp>
#include <mln/actor/scheduler.hpp>
#include <mln/gfx/backend_scope.hpp>
#include <mln/gfx/headless_backend.hpp>

#include <deque>
#include <memory>

using namespace mln;
using namespace mln::style;

class GeoJSONTileTest {
public:
    util::SimpleIdentity uniqueID;
    std::shared_ptr<FileSource> fileSource = std::make_shared<FakeFileSource>();
    TransformState transformState;
    util::RunLoop loop;
    AnnotationManager annotationManager{style};
    std::shared_ptr<ImageManager> imageManager = ImageManager::create();
    std::shared_ptr<GlyphManager> glyphManager = std::make_shared<GlyphManager>();
    gfx::DynamicTextureAtlasPtr dynamicTextureAtlas;

    Tileset tileset{{"https://example.com"}, {0, 22}, "none"};
    TileParameters tileParameters;
    style::Style style;

    GeoJSONTileTest()
        : tileParameters{.pixelRatio = 1.0,
                         .debugOptions = MapDebugOptions(),
                         .transformState = transformState,
                         .fileSource = fileSource,
                         .mode = MapMode::Continuous,
                         .annotationManager = annotationManager.makeWeakPtr(),
                         .imageManager = imageManager,
                         .glyphManager = glyphManager,
                         .prefetchZoomDelta = 0,
                         .threadPool = {Scheduler::GetBackground(), uniqueID},
                         .dynamicTextureAtlas = dynamicTextureAtlas},
          style{fileSource, 1, tileParameters.threadPool} {}
};

namespace {

class FakeGeoJSONData : public GeoJSONData {
public:
    FakeGeoJSONData(TileFeatures features_)
        : features(std::move(features_)) {}

    void getTile(const CanonicalTileID&, const std::function<void(TileFeatures)>& fn, bool) final {
        assert(fn);
        fn(features);
    }

    Features getChildren(const std::uint32_t) final { return {}; }

    Features getLeaves(const std::uint32_t, const std::uint32_t, const std::uint32_t) final { return {}; }

    std::uint8_t getClusterExpansionZoom(std::uint32_t) final { return 0; }

private:
    TileFeatures features;
};

} // namespace

TEST(GeoJSONTile, SynchronousUpdate) {
    GeoJSONTileTest test;

    CircleLayer layer("circle", "source");

    mapbox::feature::feature_collection<int16_t> features;
    features.push_back(mapbox::feature::feature<int16_t>{mapbox::geometry::point<int16_t>(0, 0)});
    auto data = std::make_shared<FakeGeoJSONData>(std::move(features));
    TileParameters tileParameters = test.tileParameters;
    tileParameters.isUpdateSynchronous = true;
    GeoJSONTile tile(OverscaledTileID(0, 0, 0), "source", tileParameters, data);
    Immutable<LayerProperties> layerProperties = makeMutable<CircleLayerProperties>(
        staticImmutableCast<CircleLayer::Impl>(layer.baseImpl));
    std::vector<Immutable<LayerProperties>> layers{layerProperties};
    tile.setLayers(layers, tileParameters.globalState);
    ASSERT_TRUE(tile.isComplete());
    ASSERT_TRUE(tile.isRenderable());
}

TEST(GeoJSONTile, Issue7648) {
    GeoJSONTileTest test;

    CircleLayer layer("circle", "source");

    mapbox::feature::feature_collection<int16_t> features;
    features.push_back(mapbox::feature::feature<int16_t>{mapbox::geometry::point<int16_t>(0, 0)});
    auto data = std::make_shared<FakeGeoJSONData>(std::move(features));
    GeoJSONTile tile(OverscaledTileID(0, 0, 0), "source", test.tileParameters, data);
    Immutable<LayerProperties> layerProperties = makeMutable<CircleLayerProperties>(
        staticImmutableCast<CircleLayer::Impl>(layer.baseImpl));
    StubTileObserver observer;
    observer.tileChanged = [&](const Tile&) {
        // Once present, the bucket should never "disappear", which would cause
        // flickering.
        ASSERT_TRUE(tile.layerPropertiesUpdated(layerProperties));
    };

    std::vector<Immutable<LayerProperties>> layers{layerProperties};
    tile.setLayers(layers, test.tileParameters.globalState);
    tile.setObserver(&observer);

    while (!tile.isComplete()) {
        test.loop.runOnce();
    }

    tile.updateData(data, false, test.tileParameters.isUpdateSynchronous);
    while (!tile.isComplete()) {
        test.loop.runOnce();
    }
}

// A label lane tile lays a layer change out inline, while the lane's worker
// may still be laying out a body with the old layers: that older result,
// coming after the inline one, must not replace it.
TEST(GeoJSONTile, ALayoutOlderThanTheOneTakenIsDropped) {
    GeoJSONTileTest test;
    GeoJSONTile tile(OverscaledTileID(0, 0, 0),
                     "source",
                     test.tileParameters,
                     std::make_shared<FakeGeoJSONData>(mapbox::feature::feature_collection<int16_t>{}));
    const auto layout = [] {
        return std::make_shared<GeometryTile::LayoutResult>(mln::unordered_map<std::string, LayerRenderData>{},
                                                            std::make_shared<FeatureIndex>(nullptr),
                                                            gfx::GlyphAtlas{},
                                                            gfx::ImageAtlas{},
                                                            nullptr);
    };
    auto newer = layout();
    const auto* newerIndex = newer->featureIndex.get();
    tile.onLayout(std::move(newer), 5);
    ASSERT_EQ(newerIndex, tile.getFeatureIndex().get());
    tile.onLayout(layout(), 3);
    EXPECT_EQ(newerIndex, tile.getFeatureIndex().get()) << "an older layout replaced the newer one";
    auto same = layout();
    const auto* sameIndex = same->featureIndex.get();
    tile.onLayout(std::move(same), 5);
    EXPECT_EQ(sameIndex, tile.getFeatureIndex().get()) << "a layout as new as the last one was dropped";
}

// The landing limit's kept layouts are bounded: a stream of
// ten bodies during one hold keeps at most `maxKeptLayouts`, and raising the
// limit frees every kept layout at or below it but the one that lands.
TEST(GeoJSONTile, AStreamOfBodiesDuringOneHoldKeepsABoundedNumberOfLayouts) {
    GeoJSONTileTest test;
    GeoJSONTile tile(OverscaledTileID(0, 0, 0),
                     "source",
                     test.tileParameters,
                     std::make_shared<FakeGeoJSONData>(mapbox::feature::feature_collection<int16_t>{}));
    const auto layout = [] {
        return std::make_shared<GeometryTile::LayoutResult>(mln::unordered_map<std::string, LayerRenderData>{},
                                                            std::make_shared<FeatureIndex>(nullptr),
                                                            gfx::GlyphAtlas{},
                                                            gfx::ImageAtlas{},
                                                            nullptr);
    };
    tile.setLandingLimit(0);
    for (uint64_t generation = 1; generation <= 10; ++generation) {
        tile.setBodyGeneration(generation);
        tile.onLayout(layout(), 100 + generation);
        EXPECT_LE(tile.keptLayoutCount(), GeometryTile::maxKeptLayouts) << "after body " << generation;
    }
    EXPECT_EQ(GeometryTile::maxKeptLayouts, tile.keptLayoutCount());
    // Kept: 7..10. Raising the limit to 8 lands 8 and frees 7; 9 and 10 stay.
    tile.setLandingLimit(8);
    EXPECT_EQ(2u, tile.keptLayoutCount());
    tile.setLandingLimit(std::nullopt);
    EXPECT_EQ(0u, tile.keptLayoutCount());
}

// Tests that tiles remain renderable if they have been renderable and then had
// an error sent to them, e.g. when revalidating/refreshing the request.
TEST(GeoJSONTile, Issue9927) {
    GeoJSONTileTest test;

    CircleLayer layer("circle", "source");

    mapbox::feature::feature_collection<int16_t> features;
    features.push_back(mapbox::feature::feature<int16_t>{mapbox::geometry::point<int16_t>(0, 0)});
    auto data = std::make_shared<FakeGeoJSONData>(std::move(features));
    GeoJSONTile tile(OverscaledTileID(0, 0, 0), "source", test.tileParameters, data);

    Immutable<LayerProperties> layerProperties = makeMutable<CircleLayerProperties>(
        staticImmutableCast<CircleLayer::Impl>(layer.baseImpl));
    std::vector<Immutable<LayerProperties>> layers{layerProperties};
    tile.setLayers(layers, test.tileParameters.globalState);

    while (!tile.isComplete()) {
        test.loop.runOnce();
    }

    ASSERT_TRUE(tile.isRenderable());
    ASSERT_TRUE(tile.layerPropertiesUpdated(layerProperties));

    // Make sure that once we've had a renderable tile and then receive
    // erroneous data, we retain the previously rendered data and keep the tile
    // renderable.
    tile.setError(std::make_exception_ptr(std::runtime_error("Connection offline")));
    ASSERT_TRUE(tile.isRenderable());
    ASSERT_TRUE(tile.layerPropertiesUpdated(layerProperties));

    // Then simulate a parsing failure and make sure that we keep it renderable
    // in this situation as well. We're using 3 as a correlationID since we've
    // done two three calls that increment this counter (as part of the
    // GeoJSONTile constructor, setLayers, and setPlacementConfig).
    tile.onError(std::make_exception_ptr(std::runtime_error("Parse error")), 3);
    ASSERT_TRUE(tile.isRenderable());
    ASSERT_TRUE(tile.layerPropertiesUpdated(layerProperties));
}

namespace {

/** Rasterizes every glyph locally, so the glyph manager has them at once: getGlyphs answers inside the call. */
class EveryGlyphLocal : public LocalGlyphRasterizer {
public:
    bool canRasterizeGlyph(const FontStack&, GlyphID) override { return true; }
    Glyph rasterizeGlyph(const FontStack&, GlyphID glyphID) override {
        Glyph glyph;
        glyph.id = glyphID;
        glyph.metrics.width = 10;
        glyph.metrics.height = 10;
        glyph.metrics.advance = 12;
        glyph.bitmap = AlphaImage(Size(16, 16));
        return glyph;
    }
};

/** A symbol layer with both an icon and a text, on one point; the icon's image is in the image manager. */
std::unique_ptr<SymbolLayer> iconAndTextLayer() {
    auto layer = std::make_unique<SymbolLayer>("symbol", "source");
    layer->setIconImage(expression::Image("pin"));
    layer->setTextField(expression::Formatted("ab"));
    layer->setTextFont({{"Test Stack"}});
    return layer;
}

struct IconAndTextTile {
    GeoJSONTileTest test;
    // A real texture atlas: the layout takes glyph and icon positions from it,
    // and builds no symbol without them.
    std::unique_ptr<gfx::HeadlessBackend> backend = gfx::HeadlessBackend::Create({256, 256});
    gfx::BackendScope scope{*backend->getRendererBackend()};
    std::shared_ptr<gfx::DynamicTextureAtlas> atlas = std::make_shared<gfx::DynamicTextureAtlas>(
        backend->getRendererBackend()->getContext());
    std::unique_ptr<SymbolLayer> layer = iconAndTextLayer();
    Immutable<LayerProperties> layerProperties = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(layer->baseImpl));
    std::shared_ptr<FakeGeoJSONData> data;

    explicit IconAndTextTile(std::shared_ptr<GlyphManager> glyphs) {
        test.tileParameters.glyphManager = std::move(glyphs);
        test.tileParameters.dynamicTextureAtlas = atlas;
        test.imageManager->addImage(makeMutable<style::Image::Impl>("pin", PremultipliedImage({16, 16}), 1.0f));
        test.imageManager->setLoaded(true);
        mapbox::feature::feature_collection<int16_t> features;
        features.push_back(mapbox::feature::feature<int16_t>{mapbox::geometry::point<int16_t>(2048, 2048)});
        data = std::make_shared<FakeGeoJSONData>(std::move(features));
    }

    // The atlas keeps its glyph and icon textures for the renderer to free;
    // with no renderer here, the context would assert on them at its end. It
    // is let go instead: a test process ends soon after.
    ~IconAndTextTile() {
        (void)new std::shared_ptr<gfx::DynamicTextureAtlas>(atlas);
        (void)backend.release();
    }

    /** Frees the tile and the glyph manager. A test whose glyphs come from a
     * file source made after this fixture calls it first: the manager's
     * requests are removed from that file source when the manager goes, so the
     * manager must go before it. */
    void releaseGlyphs(std::unique_ptr<GeoJSONTile> tile) {
        std::weak_ptr<GlyphManager> glyphs = test.tileParameters.glyphManager;
        tile.reset();
        test.tileParameters.glyphManager.reset();
        ASSERT_TRUE(glyphs.expired()) << "the glyph manager outlives its file source";
    }

    /** The layer's symbol bucket, or null for none. */
    const SymbolBucket* bucket(GeoJSONTile& tile) {
        auto renderData = tile.createRenderData();
        return static_cast<const SymbolBucket*>(renderData->getBucket(*layer->baseImpl));
    }

    /** Builds the tile with [synchronous] updates, or on the label lane, and runs the loop until it is complete. */
    std::unique_ptr<GeoJSONTile> build(bool synchronous,
                                       std::shared_ptr<FileSource> fileSource = nullptr,
                                       bool labelLane = false) {
        TileParameters parameters = test.tileParameters;
        parameters.isUpdateSynchronous = synchronous;
        if (labelLane) parameters.labelLane = Scheduler::GetLabelLane();
        if (fileSource) parameters.fileSource = std::move(fileSource);
        auto tile = std::make_unique<GeoJSONTile>(OverscaledTileID(0, 0, 0), "source", parameters, data);
        tile->setLayers({layerProperties}, parameters.globalState);
        while (!tile->isComplete()) {
            test.loop.runOnce();
        }
        return tile;
    }
};

std::shared_ptr<StubFileSource> glyphFileSource() {
    auto fileSource = std::make_shared<StubFileSource>();
    fileSource->glyphsResponse = [](const Resource&) {
        Response response;
        response.data = std::make_shared<std::string>(util::read_file("test/fixtures/resources/glyphs.pbf"));
        return response;
    };
    return fileSource;
}

std::shared_ptr<GlyphManager> fetchedGlyphs() {
    auto glyphs = std::make_shared<GlyphManager>();
    glyphs->setURL("test/fixtures/resources/glyphs.pbf");
    return glyphs;
}

} // namespace

// The control: an asynchronous source lays out the icon and the text.
TEST(GeoJSONTile, AnAsynchronousUpdateLaysOutTheIconAndTheText) {
    IconAndTextTile t(std::make_shared<GlyphManager>(std::make_unique<EveryGlyphLocal>()));
    auto tile = t.build(false);
    const auto* bucket = t.bucket(*tile);
    ASSERT_NE(nullptr, bucket) << "no symbol bucket";
    EXPECT_TRUE(bucket->hasTextData());
    EXPECT_TRUE(bucket->hasIconData());
}

// A synchronous source (isUpdateSynchronous) with the glyphs already at hand:
// the glyph answer comes inside parse(), before the image request has gone
// out. The layout must still wait for the images and hold the icon, not lay
// out text only (Viatrail: cards drawn as bare text on Android).
TEST(GeoJSONTile, SynchronousUpdateKeepsTheIconWhenTheGlyphsAreAtHand) {
    IconAndTextTile t(std::make_shared<GlyphManager>(std::make_unique<EveryGlyphLocal>()));
    auto tile = t.build(true);
    const auto* bucket = t.bucket(*tile);
    ASSERT_NE(nullptr, bucket) << "no symbol bucket";
    EXPECT_TRUE(bucket->hasTextData());
    EXPECT_TRUE(bucket->hasIconData()) << "the layout dropped the icon";
}

// The same with glyphs fetched from the file source (not at hand), answered
// after parse() returns.
TEST(GeoJSONTile, SynchronousUpdateKeepsTheIconWhenTheGlyphsAreFetched) {
    IconAndTextTile t(fetchedGlyphs());
    // Made after the tile's run loop: its answers come on that loop's timer.
    const auto glyphFiles = glyphFileSource();
    auto tile = t.build(true, glyphFiles);
    const auto* bucket = t.bucket(*tile);
    ASSERT_NE(nullptr, bucket) << "no symbol bucket";
    EXPECT_TRUE(bucket->hasTextData());
    EXPECT_TRUE(bucket->hasIconData()) << "the layout dropped the icon";
    t.releaseGlyphs(std::move(tile));
}

// The same on the label lane: the worker on the lane, its answers through the
// tile's mailbox, with the glyphs at hand and fetched.
TEST(GeoJSONTile, ALaneUpdateKeepsTheIconWhenTheGlyphsAreAtHand) {
    IconAndTextTile t(std::make_shared<GlyphManager>(std::make_unique<EveryGlyphLocal>()));
    auto tile = t.build(false, nullptr, true);
    const auto* bucket = t.bucket(*tile);
    ASSERT_NE(nullptr, bucket) << "no symbol bucket";
    EXPECT_TRUE(bucket->hasTextData());
    EXPECT_TRUE(bucket->hasIconData()) << "the layout dropped the icon";
}

TEST(GeoJSONTile, ALaneUpdateKeepsTheIconWhenTheGlyphsAreFetched) {
    IconAndTextTile t(fetchedGlyphs());
    // Made after the tile's run loop: its answers come on that loop's timer.
    const auto glyphFiles = glyphFileSource();
    auto tile = t.build(false, glyphFiles, true);
    const auto* bucket = t.bucket(*tile);
    ASSERT_NE(nullptr, bucket) << "no symbol bucket";
    EXPECT_TRUE(bucket->hasTextData());
    EXPECT_TRUE(bucket->hasIconData()) << "the layout dropped the icon";
    t.releaseGlyphs(std::move(tile));
}

namespace {

/** Single-threaded scheduler that runs queued actor messages on demand. */
class ManualScheduler final : public Scheduler {
public:
    void schedule(std::function<void()>&& fn) override { queue.push_back(std::move(fn)); }
    void schedule(const util::SimpleIdentity, std::function<void()>&& fn) override { queue.push_back(std::move(fn)); }
    mapbox::base::WeakPtr<Scheduler> makeWeakPtr() override { return weakFactory.makeWeakPtr(); }
    void waitForEmpty(const util::SimpleIdentity) override { runAll(); }

    bool empty() const { return queue.empty(); }

    bool runOne() {
        if (queue.empty()) return false;
        auto fn = std::move(queue.front());
        queue.pop_front();
        fn();
        return true;
    }

    void runAll() {
        while (runOne()) {
        }
    }

private:
    std::deque<std::function<void()>> queue;
    mapbox::base::WeakPtrFactory<Scheduler> weakFactory{this};
    // Do not add members here, see `WeakPtrFactory`
};

void drainLaneAndLoop(ManualScheduler& lane, util::RunLoop& loop) {
    do {
        lane.runAll();
        loop.invoke([&] { loop.stop(); });
        loop.run();
    } while (!lane.empty());
}

std::shared_ptr<FakeGeoJSONData> singlePointData() {
    mapbox::feature::feature_collection<int16_t> features;
    features.push_back(mapbox::feature::feature<int16_t>{mapbox::geometry::point<int16_t>(2048, 2048)});
    return std::make_shared<FakeGeoJSONData>(std::move(features));
}

Response testGlyphResponse() {
    Response response;
    response.data = std::make_shared<std::string>(util::read_file("test/fixtures/resources/glyphs.pbf"));
    return response;
}

bool respondByUrl(FakeFileSource& fileSource, const std::string& needle, const Response& response) {
    for (auto* req : fileSource.requests) {
        if (req->resource.url.find(needle) != std::string::npos) {
            auto callback = req->callback;
            callback(response);
            return true;
        }
    }
    return false;
}

} // namespace

// A reused tile whose earlier body has an unanswered glyph request must still
// complete layout when a new body that needs no glyphs arrives.
TEST(GeoJSONTile, ReusedTileCompletesEmptyBodyWithStalledGlyphRequest) {
    GeoJSONTileTest test;
    auto fakeFileSource = std::static_pointer_cast<FakeFileSource>(test.fileSource);
    test.glyphManager->setURL("http://glyphs/{fontstack}/{range}.pbf");

    SymbolLayer symbolLayer("symbol", "source");
    symbolLayer.setTextField(expression::Formatted("ab"));
    symbolLayer.setTextFont({{"Test Stack"}});
    Immutable<LayerProperties> symbolProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(symbolLayer.baseImpl));

    auto body1 = singlePointData();
    auto body2 = std::make_shared<FakeGeoJSONData>(mapbox::feature::feature_collection<int16_t>{});

    auto lane = std::make_shared<ManualScheduler>();
    TileParameters params = test.tileParameters;
    params.labelLane = lane;

    StubTileObserver observer;
    int tileChangedCount = 0;
    observer.tileChanged = [&](const Tile&) {
        ++tileChangedCount;
    };

    GeoJSONTile tile(OverscaledTileID(0, 0, 0), "source", params, body1, &observer);
    tile.setLayers({symbolProps}, params.globalState);
    drainLaneAndLoop(*lane, test.loop);

    ASSERT_EQ(1u, fakeFileSource->requests.size());
    ASSERT_FALSE(tile.isComplete());
    ASSERT_EQ(0, tileChangedCount);

    // Body 2 is empty (needs no glyphs); body 1's glyph request stays unanswered.
    tile.updateData(body2, /*needsRelayout=*/false, /*runSynchronously=*/false);
    drainLaneAndLoop(*lane, test.loop);

    EXPECT_TRUE(tile.isComplete()) << "empty body stuck waiting on previous body's stalled glyph request";
    EXPECT_EQ(1, tileChangedCount);
    EXPECT_EQ(1u, fakeFileSource->requests.size()) << "empty body must not re-request old glyphs";

    // A late glyph reply for body 1 must be a safe no-op with no extra layout.
    ASSERT_TRUE(fakeFileSource->respond(Resource::Kind::Glyphs, testGlyphResponse()));
    drainLaneAndLoop(*lane, test.loop);
    EXPECT_TRUE(tile.isComplete());
    EXPECT_EQ(1, tileChangedCount);
}

// reset() must clear pending parse state (layouts and glyph/image dependencies)
// so late dependency replies are ignored and a subsequent body does not stall.
TEST(GeoJSONTile, ResetTileClearsPendingParseAndIgnoresLateGlyphs) {
    GeoJSONTileTest test;
    auto fakeFileSource = std::static_pointer_cast<FakeFileSource>(test.fileSource);
    test.glyphManager->setURL("http://glyphs/{fontstack}/{range}.pbf");

    SymbolLayer symbolLayer("symbol", "source");
    symbolLayer.setTextField(expression::Formatted("ab"));
    symbolLayer.setTextFont({{"Test Stack"}});
    Immutable<LayerProperties> symbolProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(symbolLayer.baseImpl));

    auto body1 = singlePointData();
    auto body2 = std::make_shared<FakeGeoJSONData>(mapbox::feature::feature_collection<int16_t>{});

    auto lane = std::make_shared<ManualScheduler>();
    TileParameters params = test.tileParameters;
    params.labelLane = lane;

    StubTileObserver observer;
    int tileChangedCount = 0;
    observer.tileChanged = [&](const Tile&) {
        ++tileChangedCount;
    };

    GeoJSONTile tile(OverscaledTileID(0, 0, 0), "source", params, body1, &observer);
    tile.setLayers({symbolProps}, params.globalState);
    drainLaneAndLoop(*lane, test.loop);
    ASSERT_EQ(1u, fakeFileSource->requests.size());
    ASSERT_FALSE(tile.isComplete());

    // Reset clears pending layouts so a late glyph reply does not trigger coalesce().
    tile.reset();
    drainLaneAndLoop(*lane, test.loop);
    ASSERT_TRUE(lane->empty());

    ASSERT_TRUE(fakeFileSource->respond(Resource::Kind::Glyphs, testGlyphResponse()));
    ASSERT_TRUE(lane->runOne());
    EXPECT_TRUE(lane->empty()) << "reset() left stale layouts that triggered coalesce()";
    drainLaneAndLoop(*lane, test.loop);
    EXPECT_EQ(0, tileChangedCount);

    // A fresh stalled glyph request on another font stack followed by reset() and
    // an empty body must still complete layout.
    SymbolLayer otherFontLayer("symbol-2", "source");
    otherFontLayer.setTextField(expression::Formatted("cd"));
    otherFontLayer.setTextFont({{"Other Stack"}});
    Immutable<LayerProperties> otherFontProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(otherFontLayer.baseImpl));

    tile.setLayers({otherFontProps}, params.globalState);
    tile.updateData(body1, /*needsRelayout=*/false, /*runSynchronously=*/false);
    drainLaneAndLoop(*lane, test.loop);
    ASSERT_FALSE(tile.isComplete());

    tile.reset();
    tile.setLayers({otherFontProps}, params.globalState);
    tile.updateData(body2, /*needsRelayout=*/false, /*runSynchronously=*/false);
    drainLaneAndLoop(*lane, test.loop);
    EXPECT_TRUE(tile.isComplete()) << "empty body after reset() stuck on previous stalled glyph request";
    EXPECT_EQ(1, tileChangedCount);
}

// setLayersQuietly() in Idle followed by late onGlyphsAvailable() / onImagesAvailable()
// must not assert(hasPendingParseResult()) and must not emit a stale layout.
TEST(GeoJSONTile, SetLayersQuietlyInIdleIgnoresLateGlyphsAndImages) {
    GeoJSONTileTest test;
    auto fakeFileSource = std::static_pointer_cast<FakeFileSource>(test.fileSource);
    test.glyphManager->setURL("http://glyphs/{fontstack}/{range}.pbf");

    SymbolLayer symbolLayer("symbol", "source");
    symbolLayer.setIconImage(expression::Image("pin"));
    symbolLayer.setTextField(expression::Formatted("ab"));
    symbolLayer.setTextFont({{"Test Stack"}});
    Immutable<LayerProperties> symbolProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(symbolLayer.baseImpl));

    CircleLayer circleLayer("circle", "source");
    Immutable<LayerProperties> circleProps = makeMutable<CircleLayerProperties>(
        staticImmutableCast<CircleLayer::Impl>(circleLayer.baseImpl));

    auto pointData = singlePointData();
    auto lane = std::make_shared<ManualScheduler>();
    TileParameters params = test.tileParameters;
    params.labelLane = lane;

    StubTileObserver observer;
    int tileChangedCount = 0;
    observer.tileChanged = [&](const Tile&) {
        ++tileChangedCount;
    };

    GeoJSONTile tile(OverscaledTileID(0, 0, 0), "source", params, pointData, &observer);
    tile.setLayers({symbolProps}, params.globalState);
    drainLaneAndLoop(*lane, test.loop);
    ASSERT_EQ(1u, fakeFileSource->requests.size());
    ASSERT_FALSE(tile.isComplete());
    ASSERT_EQ(0, tileChangedCount);

    // Inline layout completes with circleProps and sends setLayersQuietly() to the lane worker (in Idle).
    tile.setLayersInline({circleProps}, params.globalState);
    drainLaneAndLoop(*lane, test.loop);
    ASSERT_TRUE(tile.isComplete());
    ASSERT_EQ(1, tileChangedCount);
    ASSERT_TRUE(lane->empty());

    // Late glyph reply arrives while the worker is Idle after setLayersQuietly().
    ASSERT_TRUE(fakeFileSource->respond(Resource::Kind::Glyphs, testGlyphResponse()));
    ASSERT_TRUE(lane->runOne());
    EXPECT_TRUE(lane->empty()) << "setLayersQuietly() left stale layouts that triggered coalesce() on late glyphs";
    drainLaneAndLoop(*lane, test.loop);
    EXPECT_EQ(1, tileChangedCount) << "late glyphs after setLayersQuietly() emitted a layout";

    // Late image reply arrives while the worker is Idle after setLayersQuietly().
    test.imageManager->addImage(makeMutable<style::Image::Impl>("pin", PremultipliedImage({16, 16}), 1.0f));
    test.imageManager->setLoaded(true);
    ASSERT_TRUE(lane->runOne());
    EXPECT_TRUE(lane->empty()) << "late images after setLayersQuietly() triggered coalesce()";
    drainLaneAndLoop(*lane, test.loop);
    EXPECT_EQ(1, tileChangedCount) << "late images after setLayersQuietly() emitted a layout";
    EXPECT_TRUE(tile.isComplete());
}

// A narrower follow-up glyph request on a reused tile must replace the prior
// request in GlyphManager so the dropped range arriving first cannot notify
// with std::nullopt and permanently poison a glyph that is still in flight.
TEST(GeoJSONTile, NarrowerSecondBodyDoesNotPoisonGlyphWhenOldRangeArrivesFirst) {
    struct HeadlessAtlasGuard {
        std::unique_ptr<gfx::HeadlessBackend> backend = gfx::HeadlessBackend::Create({256, 256});
        gfx::BackendScope scope{*backend->getRendererBackend()};
        std::shared_ptr<gfx::DynamicTextureAtlas> atlas = std::make_shared<gfx::DynamicTextureAtlas>(
            backend->getRendererBackend()->getContext());

        ~HeadlessAtlasGuard() {
            // Same teardown rule as IconAndTextTile: no renderer owns the atlas textures.
            (void)new std::shared_ptr<gfx::DynamicTextureAtlas>(atlas);
            (void)backend.release();
        }
    };

    HeadlessAtlasGuard headless;
    GeoJSONTileTest test;

    auto fakeFileSource = std::static_pointer_cast<FakeFileSource>(test.fileSource);
    test.glyphManager->setURL("http://glyphs/{fontstack}/{range}.pbf");

    SymbolLayer symA("sym-a", "source");
    symA.setTextField(expression::Formatted("a"));
    symA.setTextFont({{"FontA"}});
    Immutable<LayerProperties> symAProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(symA.baseImpl));

    SymbolLayer symB("sym-b", "source");
    symB.setTextField(expression::Formatted("b"));
    symB.setTextFont({{"FontB"}});
    Immutable<LayerProperties> symBProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(symB.baseImpl));

    auto pointData = singlePointData();
    auto lane = std::make_shared<ManualScheduler>();
    TileParameters params = test.tileParameters;
    params.dynamicTextureAtlas = headless.atlas;
    params.labelLane = lane;

    StubTileObserver observer;
    int tileChangedCount = 0;
    observer.tileChanged = [&](const Tile&) {
        ++tileChangedCount;
    };

    GeoJSONTile tile(OverscaledTileID(0, 0, 0), "source", params, pointData, &observer);
    tile.setLayers({symAProps, symBProps}, params.globalState);
    drainLaneAndLoop(*lane, test.loop);

    ASSERT_EQ(2u, fakeFileSource->requests.size());
    ASSERT_FALSE(tile.isComplete());
    ASSERT_EQ(0, tileChangedCount);

    // Narrower follow-up needs only FontA while both FontA and FontB are still in flight.
    tile.setLayers({symAProps}, params.globalState);
    drainLaneAndLoop(*lane, test.loop);

    // The dropped font (FontB) arrives before FontA: must NOT notify the tile prematurely.
    ASSERT_TRUE(respondByUrl(*fakeFileSource, "FontB", testGlyphResponse()));
    drainLaneAndLoop(*lane, test.loop);
    EXPECT_FALSE(tile.isComplete()) << "dropped range notified tile prematurely with missing FontA glyph";
    EXPECT_EQ(0, tileChangedCount);

    // Now FontA arrives with real glyph 'a': tile completes with real text data (not nullopt).
    ASSERT_TRUE(respondByUrl(*fakeFileSource, "FontA", testGlyphResponse()));
    drainLaneAndLoop(*lane, test.loop);
    EXPECT_TRUE(tile.isComplete());
    EXPECT_EQ(1, tileChangedCount);

    auto renderData = tile.createRenderData();
    ASSERT_NE(nullptr, renderData);
    const auto* bucket = static_cast<const SymbolBucket*>(renderData->getBucket(*symA.baseImpl));
    ASSERT_NE(nullptr, bucket) << "symbol bucket missing for FontA";
    EXPECT_TRUE(bucket->hasTextData()) << "FontA glyph was permanently poisoned with nullopt";
}

// requestNewImages() with empty image dependencies must still bump imageCorrelationID
// so a late image reply from an earlier body is ignored while the new body has layouts.
TEST(GeoJSONTile, EmptyImageBodyIgnoresLateImagesFromPriorBody) {
    GeoJSONTileTest test;
    auto fakeFileSource = std::static_pointer_cast<FakeFileSource>(test.fileSource);
    test.glyphManager->setURL("http://glyphs/{fontstack}/{range}.pbf");

    SymbolLayer symIcon("sym-icon", "source");
    symIcon.setIconImage(expression::Image("pin"));
    Immutable<LayerProperties> symIconProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(symIcon.baseImpl));

    SymbolLayer symText("sym-text", "source");
    symText.setTextField(expression::Formatted("ab"));
    symText.setTextFont({{"Test Stack"}});
    Immutable<LayerProperties> symTextProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(symText.baseImpl));

    auto pointData = singlePointData();
    auto lane = std::make_shared<ManualScheduler>();
    TileParameters params = test.tileParameters;
    params.labelLane = lane;

    StubTileObserver observer;
    int tileChangedCount = 0;
    observer.tileChanged = [&](const Tile&) {
        ++tileChangedCount;
    };

    // Body 1 waits on "pin" from ImageManager (sprite not loaded yet).
    GeoJSONTile tile(OverscaledTileID(0, 0, 0), "source", params, pointData, &observer);
    tile.setLayers({symIconProps}, params.globalState);
    drainLaneAndLoop(*lane, test.loop);
    ASSERT_FALSE(tile.isComplete());

    // Body 2 needs no images and waits on glyphs (layouts is non-empty, worker is Idle).
    tile.setLayers({symTextProps}, params.globalState);
    drainLaneAndLoop(*lane, test.loop);
    ASSERT_EQ(1u, fakeFileSource->requests.size());
    ASSERT_FALSE(tile.isComplete());
    ASSERT_TRUE(lane->empty());

    // Late image reply from Body 1 arrives: must be rejected by imageCorrelationID
    // without calling symbolDependenciesChanged() -> coalesce().
    test.imageManager->addImage(makeMutable<style::Image::Impl>("pin", PremultipliedImage({16, 16}), 1.0f));
    test.imageManager->setLoaded(true);
    ASSERT_TRUE(lane->runOne());
    EXPECT_TRUE(lane->empty()) << "stale image reply from prior body was not rejected by imageCorrelationID";
    EXPECT_EQ(0, tileChangedCount);
}

// requestNewGlyphs() with empty glyph dependencies must still bump glyphCorrelationID
// so a late glyph reply from an earlier body is ignored while the new body has layouts.
TEST(GeoJSONTile, EmptyGlyphBodyIgnoresLateGlyphsFromPriorBody) {
    GeoJSONTileTest test;
    auto fakeFileSource = std::static_pointer_cast<FakeFileSource>(test.fileSource);
    test.glyphManager->setURL("http://glyphs/{fontstack}/{range}.pbf");

    SymbolLayer symText("sym-text", "source");
    symText.setTextField(expression::Formatted("ab"));
    symText.setTextFont({{"Test Stack"}});
    Immutable<LayerProperties> symTextProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(symText.baseImpl));

    SymbolLayer symIcon("sym-icon", "source");
    symIcon.setIconImage(expression::Image("pin"));
    Immutable<LayerProperties> symIconProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(symIcon.baseImpl));

    auto pointData = singlePointData();
    auto lane = std::make_shared<ManualScheduler>();
    TileParameters params = test.tileParameters;
    params.labelLane = lane;

    StubTileObserver observer;
    int tileChangedCount = 0;
    observer.tileChanged = [&](const Tile&) {
        ++tileChangedCount;
    };

    // Body 1 waits on glyphs from GlyphManager.
    GeoJSONTile tile(OverscaledTileID(0, 0, 0), "source", params, pointData, &observer);
    tile.setLayers({symTextProps}, params.globalState);
    drainLaneAndLoop(*lane, test.loop);
    ASSERT_EQ(1u, fakeFileSource->requests.size());
    ASSERT_FALSE(tile.isComplete());

    // Body 2 needs no glyphs and waits on "pin" (layouts is non-empty, worker is Idle).
    tile.setLayers({symIconProps}, params.globalState);
    drainLaneAndLoop(*lane, test.loop);
    ASSERT_FALSE(tile.isComplete());
    ASSERT_TRUE(lane->empty());

    // Late glyph reply from Body 1 arrives: must be rejected by glyphCorrelationID
    // without calling symbolDependenciesChanged() -> coalesce().
    ASSERT_TRUE(fakeFileSource->respond(Resource::Kind::Glyphs, testGlyphResponse()));
    ASSERT_TRUE(lane->runOne());
    EXPECT_TRUE(lane->empty()) << "stale glyph reply from prior body was not rejected by glyphCorrelationID";
    EXPECT_EQ(0, tileChangedCount);
}

// Back-to-back setLayersInline() calls must unregister the reused inlineRequestor
// from ImageManager before creating a fresh inlineWorker.
TEST(GeoJSONTile, SetLayersInlineUnregistersPriorInlineRequests) {
    class CountingImageObserver final : public ImageManagerObserver {
    public:
        int missingCount = 0;
        void onStyleImageMissing(const std::string&, const std::function<void()>& done) override {
            ++missingCount;
            done();
        }
    };

    CountingImageObserver imageObserver;
    GeoJSONTileTest test;
    auto fakeFileSource = std::static_pointer_cast<FakeFileSource>(test.fileSource);
    test.glyphManager->setURL("http://glyphs/{fontstack}/{range}.pbf");
    test.imageManager->setObserver(&imageObserver);

    SymbolLayer symIcon("sym-icon", "source");
    symIcon.setIconImage(expression::Image("missing-pin"));
    Immutable<LayerProperties> symIconProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(symIcon.baseImpl));

    SymbolLayer symText("sym-text", "source");
    symText.setTextField(expression::Formatted("ab"));
    symText.setTextFont({{"Test Stack"}});
    Immutable<LayerProperties> symTextProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(symText.baseImpl));

    auto pointData = singlePointData();
    auto lane = std::make_shared<ManualScheduler>();
    TileParameters params = test.tileParameters;
    params.labelLane = lane;

    StubTileObserver observer;
    int tileChangedCount = 0;
    observer.tileChanged = [&](const Tile&) {
        ++tileChangedCount;
    };

    GeoJSONTile tile(OverscaledTileID(0, 0, 0), "source", params, pointData, &observer);

    // Call 1: inline worker waits on "missing-pin" from ImageManager.
    tile.setLayersInline({symIconProps}, params.globalState);
    ASSERT_FALSE(tile.isComplete());

    // Call 2: inline worker needs only glyphs (no images) and must drop Call 1's image request.
    tile.setLayersInline({symTextProps}, params.globalState);
    ASSERT_EQ(1u, fakeFileSource->requests.size());
    ASSERT_FALSE(tile.isComplete());

    // Loading the sprite must NOT notify Call 1's stale missing-pin request.
    test.imageManager->setLoaded(true);
    EXPECT_EQ(0, imageObserver.missingCount) << "setLayersInline() left prior inlineRequestor registered";

    // Completing Call 2's glyph request finishes the tile cleanly.
    ASSERT_TRUE(fakeFileSource->respond(Resource::Kind::Glyphs, testGlyphResponse()));
    EXPECT_TRUE(tile.isComplete());
    EXPECT_EQ(1, tileChangedCount);

    test.imageManager->setObserver(nullptr);
}

// Back-to-back setLayersInline() calls for two different missing images while the
// sprite is already loaded must clear ImageRequestor::pendingRequests on unregister
// so the second call is not permanently stalled in notifyIfMissingImageAdded().
TEST(GeoJSONTile, SetLayersInlineUnregistersPriorMissingImageRequests) {
    class ImmediateMissingObserver final : public ImageManagerObserver {
    public:
        void onStyleImageMissing(const std::string&, const std::function<void()>& done) override { done(); }
    };

    ImmediateMissingObserver imageObserver;
    GeoJSONTileTest test;
    test.imageManager->setObserver(&imageObserver);
    test.imageManager->setLoaded(true);

    SymbolLayer symA("sym-a", "source");
    symA.setIconImage(expression::Image("missing-a"));
    Immutable<LayerProperties> symAProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(symA.baseImpl));

    SymbolLayer symB("sym-b", "source");
    symB.setIconImage(expression::Image("missing-b"));
    Immutable<LayerProperties> symBProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(symB.baseImpl));

    auto pointData = singlePointData();
    auto lane = std::make_shared<ManualScheduler>();
    TileParameters params = test.tileParameters;
    params.labelLane = lane;

    StubTileObserver observer;
    int tileChangedCount = 0;
    observer.tileChanged = [&](const Tile&) {
        ++tileChangedCount;
    };

    GeoJSONTile tile(OverscaledTileID(0, 0, 0), "source", params, pointData, &observer);

    // Call 1 schedules removePendingRequests for "missing-a" on the run loop.
    tile.setLayersInline({symAProps}, params.globalState);
    ASSERT_FALSE(tile.isComplete());

    // Call 2 runs before "missing-a"'s scheduled callback and requests "missing-b".
    tile.setLayersInline({symBProps}, params.globalState);
    ASSERT_FALSE(tile.isComplete());

    // Drain the scheduled removePendingRequests callbacks, then notify missing images.
    drainLaneAndLoop(*lane, test.loop);
    test.imageManager->notifyIfMissingImageAdded();

    EXPECT_TRUE(tile.isComplete()) << "leaked pendingRequests stalled missing-image inline layout";
    EXPECT_EQ(1, tileChangedCount);

    test.imageManager->setObserver(nullptr);
}

// Re-requesting the same in-flight missing image from a sole requestor (via
// back-to-back setLayersInline() while onStyleImageMissing() is still deferred)
// must wait for the icon instead of completing early with an empty iconMap.
TEST(GeoJSONTile, SetLayersInlineReRequestingSameMissingImageWaitsForIcon) {
    struct HeadlessAtlasGuard {
        std::unique_ptr<gfx::HeadlessBackend> backend = gfx::HeadlessBackend::Create({256, 256});
        gfx::BackendScope scope{*backend->getRendererBackend()};
        std::shared_ptr<gfx::DynamicTextureAtlas> atlas = std::make_shared<gfx::DynamicTextureAtlas>(
            backend->getRendererBackend()->getContext());

        ~HeadlessAtlasGuard() {
            (void)new std::shared_ptr<gfx::DynamicTextureAtlas>(atlas);
            (void)backend.release();
        }
    };

    class DeferredMissingObserver final : public ImageManagerObserver {
    public:
        std::vector<std::function<void()>> pendingDone;
        void onStyleImageMissing(const std::string&, const std::function<void()>& done) override {
            pendingDone.push_back(done);
        }
    };

    HeadlessAtlasGuard headless;
    DeferredMissingObserver imageObserver;
    GeoJSONTileTest test;
    test.imageManager->setObserver(&imageObserver);
    test.imageManager->setLoaded(true);

    SymbolLayer symPin("sym-pin", "source");
    symPin.setIconImage(expression::Image("deferred-pin"));
    Immutable<LayerProperties> symPinProps = makeMutable<SymbolLayerProperties>(
        staticImmutableCast<SymbolLayer::Impl>(symPin.baseImpl));

    auto pointData = singlePointData();
    auto lane = std::make_shared<ManualScheduler>();
    TileParameters params = test.tileParameters;
    params.dynamicTextureAtlas = headless.atlas;
    params.labelLane = lane;

    StubTileObserver observer;
    int tileChangedCount = 0;
    observer.tileChanged = [&](const Tile&) {
        ++tileChangedCount;
    };

    GeoJSONTile tile(OverscaledTileID(0, 0, 0), "source", params, pointData, &observer);

    // Call 1 dispatches onStyleImageMissing("deferred-pin"), held deferred by observer.
    tile.setLayersInline({symPinProps}, params.globalState);
    ASSERT_EQ(1u, imageObserver.pendingDone.size());
    ASSERT_FALSE(tile.isComplete());

    // Call 2 re-requests the same "deferred-pin" while Call 1's callback is still pending.
    tile.setLayersInline({symPinProps}, params.globalState);
    ASSERT_EQ(1u, imageObserver.pendingDone.size());

    // Frame tick before the client supplies "deferred-pin" must NOT complete early.
    test.imageManager->notifyIfMissingImageAdded();
    EXPECT_FALSE(tile.isComplete()) << "sole requestor re-requesting same missing image completed early without icon";
    EXPECT_EQ(0, tileChangedCount);

    // Now the client adds "deferred-pin" and invokes done(); the tile completes with the icon.
    test.imageManager->addImage(makeMutable<style::Image::Impl>("deferred-pin", PremultipliedImage({16, 16}), 1.0f));
    imageObserver.pendingDone.front()();
    drainLaneAndLoop(*lane, test.loop);
    test.imageManager->notifyIfMissingImageAdded();

    EXPECT_TRUE(tile.isComplete());
    EXPECT_EQ(1, tileChangedCount);
    auto renderData = tile.createRenderData();
    ASSERT_NE(nullptr, renderData);
    const auto* bucket = static_cast<const SymbolBucket*>(renderData->getBucket(*symPin.baseImpl));
    ASSERT_NE(nullptr, bucket) << "symbol bucket missing for deferred-pin";
    EXPECT_TRUE(bucket->hasIconData()) << "re-requested missing icon was dropped";

    test.imageManager->setObserver(nullptr);
}

// setLayersQuietly() arriving while the worker is in NeedsSymbolLayout must
// reset the coalescing state so coalesced() does not run parse().
TEST(GeoJSONTile, SetLayersQuietlyDuringNeedsSymbolLayoutDoesNotParse) {
    GeoJSONTileTest test;

    CircleLayer circleLayer("circle", "source");
    Immutable<LayerProperties> circleProps = makeMutable<CircleLayerProperties>(
        staticImmutableCast<CircleLayer::Impl>(circleLayer.baseImpl));

    auto pointData = singlePointData();
    auto lane = std::make_shared<ManualScheduler>();
    TileParameters params = test.tileParameters;
    params.labelLane = lane;

    StubTileObserver observer;
    int tileChangedCount = 0;
    observer.tileChanged = [&](const Tile&) {
        ++tileChangedCount;
    };

    // Queue [setData, setShowCollisionBoxes, setLayersQuietly] before draining the lane.
    GeoJSONTile tile(OverscaledTileID(0, 0, 0), "source", params, pointData, &observer);
    tile.setShowCollisionBoxes(true);
    tile.setLayersInline({circleProps}, params.globalState);
    ASSERT_TRUE(tile.isComplete());
    ASSERT_EQ(1, tileChangedCount);

    // 1. setData: Idle -> Coalescing (queues coalesced at back of mailbox).
    ASSERT_TRUE(lane->runOne());
    // 2. setShowCollisionBoxes: Coalescing -> NeedsSymbolLayout.
    ASSERT_TRUE(lane->runOne());
    // 3. setLayersQuietly while state == NeedsSymbolLayout -> Coalescing.
    ASSERT_TRUE(lane->runOne());
    // 4. coalesced: must transition Coalescing -> Idle without calling parse()/coalesce().
    ASSERT_TRUE(lane->runOne());
    EXPECT_TRUE(lane->empty()) << "setLayersQuietly() in NeedsSymbolLayout let coalesced() trigger parse()";

    drainLaneAndLoop(*lane, test.loop);
    EXPECT_EQ(1, tileChangedCount);
}
