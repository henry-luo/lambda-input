#pragma once

// native clips and imported channel fanout share the same bounded track storage.
static constexpr unsigned SCENE3D_ANIMATION_TRACK_LIMIT = 1024;
// One vector track may carry the complete weight set of a morphing mesh.
static constexpr unsigned SCENE3D_ANIMATION_COMPONENT_LIMIT = 2048;
// Numeric arrays decoded for a scene share this total component budget.
static constexpr unsigned SCENE3D_ANIMATION_STREAM_LIMIT = 1048576;
// Each position or normal delta stream is bounded independently of target count.
static constexpr unsigned SCENE3D_MORPH_COMPONENT_LIMIT = 262144 * 6;
// native skinning palettes and imported/exported joints share this bound.
static constexpr unsigned SCENE3D_SKIN_BONE_LIMIT = 256;
