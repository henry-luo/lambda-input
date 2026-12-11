#pragma once

#include "arraylist.hpp"
#include "procgen/predicates.h"

namespace lam {

// Both entry points append face-local corner indices in the input winding.
// Imported assets retain their tolerance and straight-corner recovery.
const char* tessellate_import_polygon(const double* positions, size_t count,
                                     ArrayList<unsigned>& triangles, double* normal = nullptr);

// The authored-mesh path preserves every boundary corner and rejects crossings.
// The caller supplies the exact fallback so lib has no Lambda runtime dependency.
const char* tessellate_simple_polygon(const double* positions, size_t count,
                                     ArrayList<unsigned>& triangles, ProcgenExactPredicate exact);

}  // namespace lam
