#include <mln/test/fixture_log_observer.hpp>
#include <mln/test/util.hpp>

#include <mln/gfx/fill_generator.hpp>
#include <mln/renderer/buckets/fill_bucket.hpp>

#include <cstdlib>
#include <limits>
#include <string>

using namespace mln;

TEST(FillBucket, TracksSDFPatternsPerLayer) {
    FixtureLog log;
    FillBucket::PossiblyEvaluatedLayoutProperties layout;
    FillBucket bucket{layout, {}, 5.0f, 1};

    bucket.recordSDFPattern("sdf-layer", true);
    bucket.recordSDFPattern("rgba-layer", false);

    EXPECT_TRUE(bucket.isSDFPattern("sdf-layer"));
    EXPECT_FALSE(bucket.isSDFPattern("rgba-layer"));
    EXPECT_FALSE(bucket.isSDFPattern("missing-layer"));
    EXPECT_TRUE(log.empty());
}

TEST(FillBucket, WarnsOnceForMixedPatternTypesPerBucket) {
    FixtureLog log;
    FillBucket::PossiblyEvaluatedLayoutProperties layout;
    FillBucket firstBucket{layout, {}, 5.0f, 1};
    FillBucket secondBucket{layout, {}, 5.0f, 1};

    firstBucket.recordSDFPattern("mixed-layer", true);
    firstBucket.recordSDFPattern("mixed-layer", false);
    firstBucket.recordSDFPattern("mixed-layer", false);
    secondBucket.recordSDFPattern("mixed-layer", true);
    secondBucket.recordSDFPattern("mixed-layer", false);

    const FixtureLog::Message warning{
        EventSeverity::Warning,
        Event::Style,
        -1,
        "Style sheet warning: Cannot mix SDF and non-SDF fill patterns in layer \"mixed-layer\""};
    EXPECT_EQ(2u, log.count(warning));
}

TEST(FillBucket, ExteriorGlowCoverageSplitsLargePolygonWithoutFillingItsHole) {
    constexpr int halfWidth = 17000;
    GeometryCoordinates outside;
    for (int x = -halfWidth; x < halfWidth; ++x) {
        outside.emplace_back(static_cast<int16_t>(x), static_cast<int16_t>(-100 - (x & 1)));
    }
    for (int x = halfWidth - 1; x >= -halfWidth; --x) {
        outside.emplace_back(static_cast<int16_t>(x), static_cast<int16_t>(100 + (x & 1)));
    }
    outside.push_back(outside.front());
    const GeometryCoordinates hole{{-40, -40}, {-40, 40}, {40, 40}, {40, -40}, {-40, -40}};
    const GeometryCollection geometry{outside, hole};

    gfx::VertexVector<FillLayoutVertex> vertices;
    gfx::IndexVector<gfx::Triangles> indices;
    SegmentVector segments;
    gfx::generateGlowCoverageBuffers(geometry, vertices, indices, segments);
    constexpr auto limit = std::numeric_limits<uint16_t>::max();
    ASSERT_GT(vertices.elements(), limit);
    ASSERT_GT(segments.size(), 1u);

    const auto cross = [](const GeometryCoordinate& a, const GeometryCoordinate& b) {
        return static_cast<int64_t>(a.x) * b.y - static_cast<int64_t>(a.y) * b.x;
    };
    const auto twiceArea = [&](const GeometryCoordinates& ring) {
        int64_t sum = 0;
        for (std::size_t i = 1; i < ring.size(); ++i) {
            sum += cross(ring[i - 1], ring[i]);
        }
        return std::abs(sum);
    };
    const auto point = [&](const SegmentBase& segment, std::size_t index) {
        const auto& vertex = vertices.vector()[segment.vertexOffset + indices.vector()[index]].a1;
        return GeometryCoordinate{vertex[0], vertex[1]};
    };
    int64_t meshTwiceArea = 0;
    std::size_t trianglesOverHoleCenter = 0;
    for (const auto& segment : segments) {
        ASSERT_LE(segment.vertexLength, limit);
        ASSERT_EQ(segment.indexLength % 3, 0u);
        ASSERT_LE(segment.vertexOffset + segment.vertexLength, vertices.elements());
        ASSERT_LE(segment.indexOffset + segment.indexLength, indices.elements());
        for (std::size_t i = segment.indexOffset; i < segment.indexOffset + segment.indexLength; i += 3) {
            for (std::size_t j = i; j < i + 3; ++j) {
                ASSERT_LT(indices.vector()[j], segment.vertexLength);
            }
            const auto a = point(segment, i);
            const auto b = point(segment, i + 1);
            const auto c = point(segment, i + 2);
            const auto ab = cross(a, b);
            const auto bc = cross(b, c);
            const auto ca = cross(c, a);
            const auto area = std::abs(ab + bc + ca);
            meshTwiceArea += area;
            if (area > 0 && ((ab >= 0 && bc >= 0 && ca >= 0) || (ab <= 0 && bc <= 0 && ca <= 0))) {
                ++trianglesOverHoleCenter;
            }
        }
    }
    EXPECT_EQ(meshTwiceArea, twiceArea(outside) - twiceArea(hole));
    EXPECT_EQ(trianglesOverHoleCenter, 0u);
}
