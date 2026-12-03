#include <mln/gfx/fill_generator.hpp>
#include <mln/gfx/polyline_generator.hpp>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4244)
#endif

#include <mapbox/earcut.hpp>

#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <array>
#include <cassert>
#include <limits>

namespace mapbox {
namespace util {
template <>
struct nth<0, mln::GeometryCoordinate> {
    static int64_t get(const mln::GeometryCoordinate& t) { return t.x; };
};

template <>
struct nth<1, mln::GeometryCoordinate> {
    static int64_t get(const mln::GeometryCoordinate& t) { return t.y; };
};
} // namespace util
} // namespace mapbox

namespace mln {
namespace gfx {

struct GeometryTooLongException : std::exception {};

namespace {

std::size_t addRingVertices(gfx::VertexVector<FillLayoutVertex>& vertices, const GeometryCoordinates& ring) {
    for (auto& point : ring) {
        vertices.emplace_back(FillBucket::layoutVertex(point));
    }
    return ring.size();
}

std::size_t countVertices(const GeometryCollection& polygon) {
    std::size_t totalVertices = 0;
    for (const auto& ring : polygon) {
        totalVertices += ring.size();
    }
    return totalVertices;
}

std::size_t totalVerticesCheck(const GeometryCollection& polygon) {
    const auto count = countVertices(polygon);
    if (count > std::numeric_limits<uint16_t>::max()) throw GeometryTooLongException();
    return count;
}

void addFillIndices(SegmentVector& fillSegments,
                    gfx::IndexVector<gfx::Triangles>& fillIndexes,
                    const std::span<const uint32_t>& indices,
                    const std::size_t startVertices,
                    const std::size_t totalVertices) {
    const std::size_t nIndices = indices.size();
    assert(nIndices % 3 == 0);

    if (fillSegments.empty() ||
        fillSegments.back().vertexLength + totalVertices > std::numeric_limits<uint16_t>::max()) {
        fillSegments.emplace_back(startVertices, fillIndexes.elements());
    }

    auto& triangleSegment = fillSegments.back();
    assert(triangleSegment.vertexLength + totalVertices <= std::numeric_limits<uint16_t>::max());
    const auto triangleIndex = static_cast<uint16_t>(triangleSegment.vertexLength);

    for (std::size_t i = 0; i < nIndices; i += 3) {
        assert(
            std::max({triangleIndex + indices[i + 0], triangleIndex + indices[i + 1], triangleIndex + indices[i + 2]}) <
            triangleIndex + totalVertices);
        fillIndexes.emplace_back(
            triangleIndex + indices[i], triangleIndex + indices[i + 1], triangleIndex + indices[i + 2]);
    }

    triangleSegment.vertexLength += totalVertices;
    triangleSegment.indexLength += nIndices;
}

void addOutlineIndices(const std::size_t base,
                       const std::size_t nVertices,
                       SegmentVector& lineSegments,
                       gfx::IndexVector<gfx::Lines>& lineIndexes) {
    if (nVertices == 0) return;

    if (lineSegments.empty() || lineSegments.back().vertexLength + nVertices > std::numeric_limits<uint16_t>::max()) {
        lineSegments.emplace_back(base, lineIndexes.elements());
    }

    auto& lineSegment = lineSegments.back();
    assert(lineSegment.vertexLength <= std::numeric_limits<uint16_t>::max());
    const auto lineIndex = static_cast<uint16_t>(lineSegment.vertexLength);

    lineIndexes.emplace_back(static_cast<uint16_t>(lineIndex + nVertices - 1), lineIndex);
    for (std::size_t i = 1; i < nVertices; i++) {
        lineIndexes.emplace_back(static_cast<uint16_t>(lineIndex + i - 1), static_cast<uint16_t>(lineIndex + i));
    }

    lineSegment.vertexLength += nVertices;
    lineSegment.indexLength += nVertices * 2;
}

// Earcut keeps the polygon and its holes whole. Only the indexed triangles are
// split, so a segment boundary cannot change geometry or introduce a border.
void addSegmentedCoverage(const GeometryCollection& polygon,
                          const std::size_t totalVertices,
                          const std::span<const uint32_t> indices,
                          gfx::VertexVector<FillLayoutVertex>& vertices,
                          gfx::IndexVector<Triangles>& indexes,
                          SegmentVector& segments) {
    if (indices.empty()) return;
    assert(indices.size() % 3 == 0);

    constexpr auto unusedIndex = std::numeric_limits<uint16_t>::max();
    std::vector<GeometryCoordinate> points;
    points.reserve(totalVertices);
    for (const auto& ring : polygon) {
        points.insert(points.end(), ring.begin(), ring.end());
    }
    std::vector<uint16_t> localIndex(totalVertices, unusedIndex);
    std::vector<uint32_t> assigned;
    assigned.reserve(unusedIndex);

    const auto startSegment = [&] {
        for (const auto sourceIndex : assigned) {
            localIndex[sourceIndex] = unusedIndex;
        }
        assigned.clear();
        segments.emplace_back(vertices.elements(), indexes.elements());
    };

    startSegment();
    for (std::size_t i = 0; i < indices.size(); i += 3) {
        std::size_t needed = 0;
        for (std::size_t j = i; j < i + 3; ++j) {
            assert(indices[j] < totalVertices);
            needed += localIndex[indices[j]] == unusedIndex ? 1u : 0u;
        }
        if (segments.back().vertexLength + needed > unusedIndex) {
            startSegment();
        }
        auto& segment = segments.back();
        std::array<uint16_t, 3> triangle{};
        for (std::size_t j = i; j < i + 3; ++j) {
            const auto sourceIndex = indices[j];
            auto& local = localIndex[sourceIndex];
            if (local == unusedIndex) {
                local = static_cast<uint16_t>(segment.vertexLength++);
                assigned.push_back(sourceIndex);
                vertices.emplace_back(FillBucket::layoutVertex(points[sourceIndex]));
            }
            triangle[j - i] = local;
        }
        indexes.emplace_back(triangle[0], triangle[1], triangle[2]);
        segment.indexLength += 3;
    }
}

enum class LargePolygon {
    Reject,
    SegmentCoverage
};

void generateFillMesh(const GeometryCollection& geometry,
                      gfx::VertexVector<FillLayoutVertex>& fillVertices,
                      gfx::IndexVector<Triangles>& fillIndexes,
                      SegmentVector& fillSegments,
                      LargePolygon largePolygon) {
    for (auto& polygon : classifyRings(geometry)) {
        // Match the ordinary fill's geometry and hole limit.
        limitHoles(polygon, 500);

        const auto totalVertices = countVertices(polygon);
        if (totalVertices > std::numeric_limits<uint16_t>::max()) {
            if (largePolygon == LargePolygon::Reject) throw GeometryTooLongException();
            addSegmentedCoverage(
                polygon, totalVertices, mapbox::earcut(polygon), fillVertices, fillIndexes, fillSegments);
            continue;
        }

        const auto startVertices = fillVertices.elements();
        for (const auto& ring : polygon) {
            addRingVertices(fillVertices, ring);
        }
        const std::vector<uint32_t> indices = mapbox::earcut(polygon);
        addFillIndices(fillSegments, fillIndexes, indices, startVertices, totalVertices);
    }
}

} // namespace

void generateFillBuffers(const GeometryCollection& geometry,
                         gfx::VertexVector<FillLayoutVertex>& fillVertices,
                         gfx::IndexVector<Triangles>& fillIndexes,
                         SegmentVector& fillSegments) {
    generateFillMesh(geometry, fillVertices, fillIndexes, fillSegments, LargePolygon::Reject);
}

void generateGlowCoverageBuffers(const GeometryCollection& geometry,
                                 gfx::VertexVector<FillLayoutVertex>& fillVertices,
                                 gfx::IndexVector<Triangles>& fillIndexes,
                                 SegmentVector& fillSegments) {
    generateFillMesh(geometry, fillVertices, fillIndexes, fillSegments, LargePolygon::SegmentCoverage);
}

void generateFillAndOutineBuffers(const GeometryCollection& geometry,
                                  gfx::VertexVector<FillLayoutVertex>& vertices,
                                  gfx::IndexVector<gfx::Triangles>& fillIndexes,
                                  SegmentVector& fillSegments,
                                  gfx::IndexVector<gfx::Lines>& lineIndexes,
                                  SegmentVector& lineSegments) {
    for (auto& polygon : classifyRings(geometry)) {
        // Optimize polygons with many interior rings for earcut tessellation.
        limitHoles(polygon, 500);

        std::size_t totalVertices = totalVerticesCheck(polygon);
        std::size_t startVertices = vertices.elements();

        for (const auto& ring : polygon) {
            std::size_t base = vertices.elements();
            std::size_t nVertices = addRingVertices(vertices, ring);
            addOutlineIndices(base, nVertices, lineSegments, lineIndexes);
        }

        std::vector<uint32_t> indices = mapbox::earcut(polygon);
        addFillIndices(fillSegments, fillIndexes, indices, startVertices, totalVertices);
    }
}

void generateFillAndOutineBuffers(const GeometryCollection& geometry,
                                  gfx::VertexVector<FillLayoutVertex>& fillVertices,
                                  gfx::IndexVector<gfx::Triangles>& fillIndexes,
                                  SegmentVector& fillSegments,
                                  gfx::VertexVector<LineLayoutVertex>& lineVertices,
                                  gfx::IndexVector<gfx::Triangles>& lineIndexes,
                                  SegmentVector& lineSegments) {
    gfx::PolylineGenerator<LineLayoutVertex, SegmentBase> lineGenerator(
        lineVertices,
        LineBucket::layoutVertex,
        lineSegments,
        [](std::size_t vertexOffset, std::size_t indexOffset) -> SegmentBase {
            return SegmentBase(vertexOffset, indexOffset);
        },
        [](auto& seg) -> SegmentBase& { return seg; },
        lineIndexes);

    gfx::PolylineGeneratorOptions lineOptions;
    lineOptions.type = FeatureType::Polygon;

    for (auto& polygon : classifyRings(geometry)) {
        // Optimize polygons with many interior rings for earcut tessellation.
        limitHoles(polygon, 500);

        std::size_t totalVertices = totalVerticesCheck(polygon);
        std::size_t startVertices = fillVertices.elements();

        for (const auto& ring : polygon) {
            addRingVertices(fillVertices, ring);
            lineGenerator.generate(ring, lineOptions);
        }

        std::vector<uint32_t> indices = mapbox::earcut(polygon);
        addFillIndices(fillSegments, fillIndexes, indices, startVertices, totalVertices);
    }
}

void generateFillAndOutineBuffers(const GeometryCollection& geometry,
                                  gfx::VertexVector<FillLayoutVertex>& fillVertices,
                                  gfx::IndexVector<gfx::Triangles>& fillIndexes,
                                  SegmentVector& fillSegments,
                                  gfx::VertexVector<LineLayoutVertex>& lineVertices,
                                  gfx::IndexVector<gfx::Triangles>& lineIndexes,
                                  SegmentVector& lineSegments,
                                  gfx::IndexVector<gfx::Lines>& basicLineIndexes,
                                  SegmentVector& basicLineSegments) {
    gfx::PolylineGenerator<LineLayoutVertex, SegmentBase> lineGenerator(
        lineVertices,
        LineBucket::layoutVertex,
        lineSegments,
        [](std::size_t vertexOffset, std::size_t indexOffset) -> SegmentBase {
            return SegmentBase(vertexOffset, indexOffset);
        },
        [](auto& seg) -> SegmentBase& { return seg; },
        lineIndexes);

    gfx::PolylineGeneratorOptions lineOptions;
    lineOptions.type = FeatureType::Polygon;

    // If we have pre-tessellated geometry, multi-polygons are tessellated
    // together, so we need to add them to the fill segment all at once.
    if (!geometry.getTriangles().empty()) {
        const std::size_t startVertices = fillVertices.elements();
        std::size_t totalVertices = 0;
        for (const auto& polygon : geometry) {
            totalVertices += polygon.size();
            addRingVertices(fillVertices, polygon);
        }
        addFillIndices(fillSegments, fillIndexes, geometry.getTriangles(), startVertices, totalVertices);
        return;
    }

    for (auto& polygon : classifyRings(geometry)) {
        // Optimize polygons with many interior rings for earcut tessellation.
        limitHoles(polygon, 500);

        const std::size_t totalVertices = totalVerticesCheck(polygon);
        const std::size_t startVertices = fillVertices.elements();

        for (const auto& ring : polygon) {
            const std::size_t base = fillVertices.elements();
            const std::size_t nVertices = addRingVertices(fillVertices, ring);
            addOutlineIndices(base, nVertices, basicLineSegments, basicLineIndexes);
            lineGenerator.generate(ring, lineOptions);
        }

        // tessellate, if no triangles are provided
        std::vector<uint32_t> indices = mapbox::earcut(polygon);

        addFillIndices(fillSegments, fillIndexes, indices, startVertices, totalVertices);
    }
}

} // namespace gfx

} // namespace mln
