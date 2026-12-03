#pragma once

// shared map vocabulary keeps import, export and the native binding plan in agreement.
enum Scene3dMapSlot {
    SCENE_MAP_BASE, SCENE_MAP_METAL_ROUGH, SCENE_MAP_NORMAL, SCENE_MAP_OCCLUSION, SCENE_MAP_EMISSIVE,
    SCENE_MAP_CLEARCOAT, SCENE_MAP_CLEARCOAT_ROUGHNESS, SCENE_MAP_CLEARCOAT_NORMAL,
    SCENE_MAP_SHEEN_COLOR, SCENE_MAP_SHEEN_ROUGHNESS, SCENE_MAP_TRANSMISSION, SCENE_MAP_THICKNESS,
    SCENE_MAP_MTOON_SHADE, SCENE_MAP_MTOON_SHIFT, SCENE_MAP_MTOON_RIM, SCENE_MAP_MTOON_MATCAP,
    SCENE_MAP_MTOON_OUTLINE, SCENE_MAP_MTOON_UV_MASK, SCENE_MAP_COUNT
};
enum Scene3dMapOwner { SCENE_MAP_PBR, SCENE_MAP_ROOT, SCENE_MAP_COAT, SCENE_MAP_SHEEN, SCENE_MAP_TRANSMIT, SCENE_MAP_VOLUME, SCENE_MAP_IOR, SCENE_MAP_TOON };
struct Scene3dExtensionSpec { Scene3dMapOwner owner; const char* name; };
static const Scene3dExtensionSpec scene3d_extension_specs[]={
    {SCENE_MAP_COAT,"KHR_materials_clearcoat"},{SCENE_MAP_SHEEN,"KHR_materials_sheen"},
    {SCENE_MAP_TRANSMIT,"KHR_materials_transmission"},{SCENE_MAP_VOLUME,"KHR_materials_volume"},{SCENE_MAP_IOR,"KHR_materials_ior"}
};
static constexpr unsigned SCENE_EXTENSION_COUNT=sizeof(scene3d_extension_specs)/sizeof(*scene3d_extension_specs);
struct Scene3dMapSpec {
    const char *attribute, *gltf, *sampler;
    Scene3dMapOwner owner;
    bool srgb;
};
static const Scene3dMapSpec scene3d_map_specs[SCENE_MAP_COUNT]={
    {"texture","baseColorTexture","image",SCENE_MAP_PBR,true},
    {"metal-rough-texture","metallicRoughnessTexture","metal_rough",SCENE_MAP_PBR,false},
    {"normal-texture","normalTexture","normal_map",SCENE_MAP_ROOT,false},
    {"occlusion-texture","occlusionTexture","occlusion",SCENE_MAP_ROOT,false},
    {"emissive-texture","emissiveTexture","emissive_map",SCENE_MAP_ROOT,true},
    {"clearcoat-texture","clearcoatTexture","coat_map",SCENE_MAP_COAT,false},
    {"clearcoat-roughness-texture","clearcoatRoughnessTexture","coat_roughness_map",SCENE_MAP_COAT,false},
    {"clearcoat-normal-texture","clearcoatNormalTexture","coat_normal_map",SCENE_MAP_COAT,false},
    {"sheen-color-texture","sheenColorTexture","sheen_color_map",SCENE_MAP_SHEEN,true},
    {"sheen-roughness-texture","sheenRoughnessTexture","sheen_roughness_map",SCENE_MAP_SHEEN,false},
    {"transmission-texture","transmissionTexture","transmission_map",SCENE_MAP_TRANSMIT,false},
    {"thickness-texture","thicknessTexture","thickness_map",SCENE_MAP_VOLUME,false},
    {"mtoon-shade-texture","shadeMultiplyTexture","mtoon_shade_map",SCENE_MAP_TOON,true},
    {"mtoon-shift-texture","shadingShiftTexture","mtoon_shift_map",SCENE_MAP_TOON,false},
    {"mtoon-rim-texture","rimMultiplyTexture","mtoon_rim_map",SCENE_MAP_TOON,true},
    {"mtoon-matcap-texture","matcapTexture","mtoon_matcap_map",SCENE_MAP_TOON,true},
    {"mtoon-outline-texture","outlineWidthMultiplyTexture","mtoon_outline_map",SCENE_MAP_TOON,false},
    {"mtoon-uv-mask-texture","uvAnimationMaskTexture","mtoon_uv_mask_map",SCENE_MAP_TOON,false}
};

enum Scene3dPhysicalValue {
    SCENE_COAT_FACTOR, SCENE_COAT_ROUGHNESS, SCENE_COAT_NORMAL_SCALE,
    SCENE_SHEEN_FACTOR, SCENE_SHEEN_ROUGHNESS, SCENE_TRANSMISSION, SCENE_IOR, SCENE_THICKNESS,
    SCENE_ATTENUATION_DISTANCE, SCENE_PHYSICAL_COUNT
};
enum Scene3dPhysicalRange { SCENE_UNIT, SCENE_FINITE, SCENE_NONNEGATIVE, SCENE_REFRACTION, SCENE_DISTANCE };
struct Scene3dPhysicalSpec {
    const char* attribute; float fallback; Scene3dPhysicalRange range;
    Scene3dMapOwner owner; const char* gltf; float gltf_fallback;
};
static const Scene3dPhysicalSpec scene3d_physical_specs[SCENE_PHYSICAL_COUNT]={
    {"clearcoat",0,SCENE_UNIT,SCENE_MAP_COAT,"clearcoatFactor",0},
    {"clearcoat-roughness",0,SCENE_UNIT,SCENE_MAP_COAT,"clearcoatRoughnessFactor",0},
    {"clearcoat-normal-scale",1,SCENE_FINITE,SCENE_MAP_COAT,nullptr,1},
    {"sheen",0,SCENE_UNIT,SCENE_MAP_SHEEN,nullptr,0},
    {"sheen-roughness",1,SCENE_UNIT,SCENE_MAP_SHEEN,"sheenRoughnessFactor",0},
    {"transmission",0,SCENE_UNIT,SCENE_MAP_TRANSMIT,"transmissionFactor",0},
    {"ior",1.5f,SCENE_REFRACTION,SCENE_MAP_IOR,"ior",1.5f},
    {"thickness",0,SCENE_NONNEGATIVE,SCENE_MAP_VOLUME,"thicknessFactor",0},
    // omitted distance means no absorption; zero is internal and is never an authored distance.
    {"attenuation-distance",0,SCENE_DISTANCE,SCENE_MAP_VOLUME,"attenuationDistance",0}
};
static inline bool scene3d_range_valid(Scene3dPhysicalRange range,double value,bool authored) {
    switch(range) {
    case SCENE_UNIT:return value>=0&&value<=1;
    case SCENE_NONNEGATIVE:return value>=0;
    case SCENE_REFRACTION:return value>=1;
    case SCENE_DISTANCE:return value>0||(!authored&&value==0);
    default:return true; // callers reject nonfinite numbers before this range check.
    }
}
static inline bool scene3d_physical_valid(const Scene3dPhysicalSpec& spec,double value,bool authored) {
    return scene3d_range_valid(spec.range,value,authored);
}
// MToon import and rendering share defaults and ranges, including animated edits.
enum Scene3dMtoonValue { SCENE_TOON_SHIFT, SCENE_TOON_TOONY, SCENE_TOON_SHIFT_SCALE,
    SCENE_TOON_RIM_MIX, SCENE_TOON_RIM_POWER, SCENE_TOON_RIM_LIFT,
    SCENE_TOON_OUTLINE_WIDTH, SCENE_TOON_OUTLINE_MIX,
    SCENE_TOON_UV_SCROLL_X, SCENE_TOON_UV_SCROLL_Y, SCENE_TOON_UV_ROTATION,
    SCENE_TOON_GI_EQUALIZATION, SCENE_TOON_VALUE_COUNT };
struct Scene3dMtoonSpec { const char *attribute, *gltf; double fallback; Scene3dPhysicalRange range; };
static const Scene3dMtoonSpec scene3d_mtoon_specs[SCENE_TOON_VALUE_COUNT]={
    {"mtoon-shift","shadingShiftFactor",0,SCENE_FINITE},
    {"mtoon-toony","shadingToonyFactor",.9,SCENE_UNIT},
    {"mtoon-shift-scale",nullptr,1,SCENE_FINITE},
    {"mtoon-rim-mix","rimLightingMixFactor",1,SCENE_UNIT},
    {"mtoon-rim-power","parametricRimFresnelPowerFactor",5,SCENE_NONNEGATIVE},
    {"mtoon-rim-lift","parametricRimLiftFactor",0,SCENE_FINITE},
    {"mtoon-outline-width","outlineWidthFactor",0,SCENE_NONNEGATIVE},
    {"mtoon-outline-mix","outlineLightingMixFactor",1,SCENE_UNIT},
    {"mtoon-uv-scroll-x","uvAnimationScrollXSpeedFactor",0,SCENE_FINITE},
    {"mtoon-uv-scroll-y","uvAnimationScrollYSpeedFactor",0,SCENE_FINITE},
    {"mtoon-uv-rotation","uvAnimationRotationSpeedFactor",0,SCENE_FINITE},
    {"mtoon-gi-equalization","giEqualizationFactor",.9,SCENE_UNIT}
};
enum Scene3dMtoonColor { SCENE_TOON_SHADE, SCENE_TOON_RIM, SCENE_TOON_MATCAP, SCENE_TOON_OUTLINE, SCENE_TOON_COLOR_COUNT };
struct Scene3dMtoonColorSpec { const char *attribute, *gltf, *fallback; double gltf_fallback; };
static const Scene3dMtoonColorSpec scene3d_mtoon_colors[SCENE_TOON_COLOR_COUNT]={
    {"mtoon-shade","shadeColorFactor","#000000",0}, {"mtoon-rim","parametricRimColorFactor","#000000",0},
    {"mtoon-matcap","matcapFactor","#ffffff",1}, {"mtoon-outline","outlineColorFactor","#000000",0}
};
// VRMC_materials_mtoon limits queue offsets within each alpha/depth-write group.
static inline bool scene3d_mtoon_queue_valid(int offset,bool blend,bool depth_write) {
    return !blend ? offset==0 : depth_write ? offset>=0 && offset<=9 : offset>=-9 && offset<=0;
}
enum Scene3dPhysicalColor { SCENE_SHEEN_COLOR, SCENE_ATTENUATION_COLOR, SCENE_PHYSICAL_COLORS };
struct Scene3dPhysicalColorSpec {
    const char *attribute,*sampler,*fallback; Scene3dMapOwner owner; const char* gltf;
    float gltf_fallback; int factor;
};
static const Scene3dPhysicalColorSpec scene3d_physical_colors[SCENE_PHYSICAL_COLORS]={
    {"sheen-color","sheen_color","#ffffff",SCENE_MAP_SHEEN,"sheenColorFactor",0,SCENE_SHEEN_FACTOR},
    {"attenuation-color","attenuation_color","#ffffff",SCENE_MAP_VOLUME,"attenuationColor",1,-1}
};

// native outdoor factors share admission and playback defaults; glTF has no equivalent contract.
enum Scene3dOutdoorValue {
    SCENE_WIND_STRENGTH, SCENE_WIND_HEIGHT, SCENE_WIND_FREQUENCY, SCENE_WIND_PHASE, SCENE_WIND_DIRECTION,
    SCENE_FOLIAGE_FACTOR, SCENE_FOLIAGE_THICKNESS,
    SCENE_WATER_AMPLITUDE, SCENE_WATER_FREQUENCY, SCENE_WATER_PHASE, SCENE_WATER_DIRECTION, SCENE_OUTDOOR_COUNT
};
struct Scene3dOutdoorSpec { const char* attribute; float fallback; Scene3dPhysicalRange range; bool standard; };
static const Scene3dOutdoorSpec scene3d_outdoor_specs[SCENE_OUTDOOR_COUNT]={
    {"wind-strength",0,SCENE_NONNEGATIVE,false},{"wind-height",1,SCENE_DISTANCE,false},
    {"wind-frequency",0.1f,SCENE_NONNEGATIVE,false},{"wind-phase",0,SCENE_FINITE,false},{"wind-direction",0,SCENE_FINITE,false},
    {"foliage",0,SCENE_UNIT,true},{"foliage-thickness",0.3f,SCENE_NONNEGATIVE,true},
    {"water-amplitude",0,SCENE_NONNEGATIVE,true},{"water-frequency",1,SCENE_NONNEGATIVE,true},
    {"water-phase",0,SCENE_FINITE,true},{"water-direction",0,SCENE_FINITE,true}
};
static inline bool scene3d_outdoor_valid(const Scene3dOutdoorSpec& spec,double value) {
    if(spec.range==SCENE_UNIT) return value>=0&&value<=1;
    if(spec.range==SCENE_NONNEGATIVE) return value>=0;
    if(spec.range==SCENE_DISTANCE) return value>0;
    return true;
}
