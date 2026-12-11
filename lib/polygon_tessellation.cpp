#include "polygon_tessellation.hpp"
#include <math.h>

namespace lam {
namespace {

constexpr double import_epsilon = 1e-12;

struct ProjectedPolygon {
    const double* positions;
    unsigned x, y;
    ProcgenExactPredicate exact;
    bool failed = false;

    int turn(unsigned a, unsigned b, unsigned c) {
        const double* p = positions + 3 * a;
        const double* q = positions + 3 * b;
        const double* r = positions + 3 * c;
        if (exact) {
            const double points[] = {p[x], p[y], q[x], q[y], r[x], r[y]};
            int sign = 0;
            if (!procgen_predicate_filter(points, 3, 2, false, &sign) &&
                !exact(points, 3, 2, false, &sign)) failed = true;
            return sign;
        }
        const double det = (q[x] - p[x]) * (r[y] - p[y]) - (q[y] - p[y]) * (r[x] - p[x]);
        return det > import_epsilon ? 1 : det < -import_epsilon ? -1 : 0;
    }

    bool between(unsigned a, unsigned b, unsigned c) const {
        const double* p = positions + 3 * a;
        const double* q = positions + 3 * b;
        const double* r = positions + 3 * c;
        return r[x] >= fmin(p[x], q[x]) && r[x] <= fmax(p[x], q[x]) &&
               r[y] >= fmin(p[y], q[y]) && r[y] <= fmax(p[y], q[y]);
    }

    bool crosses(unsigned a, unsigned b, unsigned c, unsigned d) {
        const int abc = turn(a, b, c), abd = turn(a, b, d);
        const int cda = turn(c, d, a), cdb = turn(c, d, b);
        return (abc * abd < 0 && cda * cdb < 0) ||
               (abc == 0 && between(a, b, c)) || (abd == 0 && between(a, b, d)) ||
               (cda == 0 && between(c, d, a)) || (cdb == 0 && between(c, d, b));
    }
};

const char* tessellate(const double* positions, size_t count, ArrayList<unsigned>& output,
                      double* face_normal, ProcgenExactPredicate exact) {
    if (!positions || count < 3 || count > 4096) return "polygon corner limit exceeded";
    double normal[3] = {};
    for (size_t i = 0; i < count; ++i) {
        const double* a = positions + 3 * i;
        const double* b = positions + 3 * ((i + 1) % count);
        for (unsigned axis = 0; axis < 3; ++axis) {
            const unsigned u = (axis + 1) % 3, v = (axis + 2) % 3;
            normal[axis] += (a[u] - b[u]) * (a[v] + b[v]);
        }
    }
    unsigned axis = 0;
    for (unsigned i = 1; i < 3; ++i)
        if (fabs(normal[i]) > fabs(normal[axis])) axis = i;
    if (exact ? normal[axis] == 0 : fabs(normal[axis]) < import_epsilon) return "degenerate polygon";
    const int winding = normal[axis] > 0 ? 1 : -1;
    ProjectedPolygon polygon{positions, (axis + 1) % 3, (axis + 2) % 3, exact};
    if (exact) {
        for (unsigned i = 0; i + 2 < count; ++i) {
            for (unsigned j = i + 2; j < count; ++j) {
                if ((j + 1) % count == i) continue;
                const bool crossing = polygon.crosses(i, i + 1, j, (j + 1) % count);
                if (polygon.failed) return "polygon orientation predicate failed";
                if (crossing) return "polygon must have a simple boundary";
            }
        }
    }

    ArrayList<unsigned> remaining;
    ArrayList<unsigned> triangles;
    if (!remaining.reserve(count) || !triangles.reserve(3 * (count - 2))) return "polygon allocation failed";
    for (unsigned i = 0; i < count; ++i) remaining.append(i);
    while (remaining.size() > 3) {
        const auto size = remaining.size();
        bool clipped = false;
        for (size_t i = 0; i < size; ++i) {
            const unsigned a = remaining[(i + size - 1) % size], b = remaining[i], c = remaining[(i + 1) % size];
            if (winding * polygon.turn(a, b, c) <= 0) continue;
            bool contains_corner = false;
            for (unsigned v : remaining) {
                if (v != a && v != b && v != c &&
                    winding * polygon.turn(a, b, v) >= 0 &&
                    winding * polygon.turn(b, c, v) >= 0 &&
                    winding * polygon.turn(c, a, v) >= 0) {
                    contains_corner = true;
                    break;
                }
            }
            if (contains_corner) continue;
            triangles.append(a);
            triangles.append(b);
            triangles.append(c);
            remaining.remove(i);
            clipped = true;
            break;
        }
        if (polygon.failed) return "polygon orientation predicate failed";
        // imported faces may repeat a neighbour or carry a corner on a straight edge
        for (size_t i = 0; !exact && !clipped && i < size; ++i) {
            if (polygon.turn(remaining[(i + size - 1) % size], remaining[i], remaining[(i + 1) % size]) == 0) {
                remaining.remove(i);
                clipped = true;
            }
        }
        if (!clipped) return "polygon is non-simple or has repeated/collinear corners";
    }
    if (exact && winding * polygon.turn(remaining[0], remaining[1], remaining[2]) <= 0)
        return polygon.failed ? "polygon orientation predicate failed" : "polygon has a degenerate triangle";
    for (unsigned corner : remaining) triangles.append(corner);
    if (!output.reserve(output.size() + triangles.size())) return "polygon allocation failed";
    for (unsigned corner : triangles) output.append(corner);
    if (face_normal) {
        const double length = hypot(hypot(normal[0], normal[1]), normal[2]);
        for (unsigned i = 0; i < 3; ++i) face_normal[i] = normal[i] / length;
    }
    return nullptr;
}

}  // namespace

const char* tessellate_import_polygon(const double* positions, size_t count,
                                     ArrayList<unsigned>& triangles, double* normal) {
    return tessellate(positions, count, triangles, normal, nullptr);
}

const char* tessellate_simple_polygon(const double* positions, size_t count,
                                     ArrayList<unsigned>& triangles, ProcgenExactPredicate exact) {
    if (!exact) return "polygon requires an exact orientation fallback";
    return tessellate(positions, count, triangles, nullptr, exact);
}

}  // namespace lam
