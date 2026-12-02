#pragma once

// native clips and imported channel fanout share the same bounded track storage.
static constexpr unsigned SCENE3D_ANIMATION_TRACK_LIMIT = 1024;
// One vector track may carry the complete weight set of a morphing mesh.
static constexpr unsigned SCENE3D_ANIMATION_COMPONENT_LIMIT = 2048;
// native skinning palettes and imported/exported joints share this bound.
static constexpr unsigned SCENE3D_SKIN_BONE_LIMIT = 256;
