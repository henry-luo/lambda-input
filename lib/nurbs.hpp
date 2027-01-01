#pragma once
#include "arraylist.hpp"
#include <stdint.h>

namespace lam::nurbs {
using Values = ArrayList<double>;
using Indices = ArrayList<uint32_t>;

// Patch axes are U then V. Curve and trim slices are concatenated in source order.
struct Source {
    Values counts, orders, knots, ranges, points, weights, forms;
    Values loops, trim_counts, trim_orders, trim_knots, trim_ranges, trim_points;
};
struct Result {
    Values positions, normals, uv, parameters, stats;
    Indices indices;
};

// keep the shared kernel independent of the host mesh and its acceleration structure.
struct PickSeed {
    double origin[3], direction[3], distance;
    double weights[3], parameters[3][2];
};

// request = [patch, operation, ...]. 0 validate, 1 evaluate, 2 tessellate, 3 snap.
// a snap returns position, normal and stats [u,v,distance,residual], or empty stats on a miss.
const char* process(const Source& source, const Values& request, Result& output, const PickSeed* seed=nullptr);
}
