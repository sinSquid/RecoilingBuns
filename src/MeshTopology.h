// The mesh edges and open boundary depend only on the welded vertex IDs and index data.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace BR
{
    class MeshTopology
    {
    public:
        using IndexBuffer = std::span<const std::uint16_t>;

        // The shape builder validates the indices while calculating normals, before constructing a topology.
        MeshTopology(std::size_t a_vertices, std::span<const std::uint32_t> a_welded, std::span<const IndexBuffer> a_buffers) :
            welded(a_welded.begin(), a_welded.end()), offsets(a_vertices + 1), open(a_vertices)
        {
            std::size_t indexCount = 0;
            for (const auto indices : a_buffers) indexCount += indices.size();
            triangles.reserve(indexCount);
            std::vector<std::uint64_t> edges;
            edges.reserve(indexCount);
            const auto add = [&](std::uint32_t a, std::uint32_t b) {
                if (a != b) edges.push_back((std::uint64_t{ std::min(a, b) } << 32) | std::max(a, b));
            };
            for (const auto indices : a_buffers) {
                triangles.insert(triangles.end(), indices.begin(), indices.end());
                for (std::size_t i = 0; i < indices.size(); i += 3) {
                    const auto a = welded[indices[i]], b = welded[indices[i + 1]], c = welded[indices[i + 2]];
                    add(a, b);
                    add(b, c);
                    add(c, a);
                }
            }
            std::sort(edges.begin(), edges.end());
            std::size_t unique = 0;
            for (std::size_t i = 0; i < edges.size();) {
                std::size_t j = i + 1;
                while (j < edges.size() && edges[j] == edges[i]) ++j;
                const auto a = static_cast<std::uint32_t>(edges[i] >> 32), b = static_cast<std::uint32_t>(edges[i]);
                ++offsets[a + 1];
                ++offsets[b + 1];
                if (j - i == 1) open[a] = open[b] = 1;
                edges[unique++] = edges[i];
                i = j;
            }
            for (std::size_t i = 1; i < offsets.size(); ++i) offsets[i] += offsets[i - 1];
            neighbors.resize(offsets.back());
            auto next = offsets;
            for (std::size_t i = 0; i < unique; ++i) {
                const auto a = static_cast<std::uint32_t>(edges[i] >> 32), b = static_cast<std::uint32_t>(edges[i]);
                neighbors[next[a]++] = b;
                neighbors[next[b]++] = a;
            }
        }

        bool Matches(std::span<const std::uint32_t> a_welded, std::span<const IndexBuffer> a_buffers) const
        {
            if (!std::ranges::equal(welded, a_welded)) return false;
            std::span<const std::uint16_t> old = triangles;
            for (const auto indices : a_buffers) {
                if (indices.size() > old.size() || !std::ranges::equal(indices, old.first(indices.size()))) return false;
                old = old.subspan(indices.size());
            }
            return old.empty();
        }

        bool IsOpen(std::uint32_t a_vertex) const { return open[a_vertex] != 0; }

        std::span<const std::uint32_t> Neighbors(std::uint32_t a_vertex) const
        {
            const auto first = offsets[a_vertex];
            return std::span(neighbors).subspan(first, offsets[a_vertex + 1] - first);
        }

    private:
        std::vector<std::uint32_t> welded, neighbors;
        std::vector<std::size_t> offsets;
        std::vector<std::uint16_t> triangles;
        std::vector<std::uint8_t> open;
    };
}
