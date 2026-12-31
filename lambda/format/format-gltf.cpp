// glTF 2.0 and GLB export of native scene element trees (Radiant_Design_GLB_VRM.md).
// skinning without enough bind information is refused rather than guessed.
#include "format.h"
#include "format-utils.hpp"
#include "../core/mark_reader.hpp"
#include "../core/lambda-decimal.hpp"
#include "lib/strbuf.h"
#include "lib/escape.h"
#include "lib/base64.h"
#include "lib/color.h"
#include "lib/mesh_primitive.h"
#include "lib/mesh_uv.h"
#include "lib/scene3d_material.h"
#include "lib/scene3d_drawable.h"
#include "lib/scene3d_animation.h"
#include "lib/scene3d_math.hpp"
#include "lib/scene3d_quaternion.hpp"
#include "lib/arraylist.hpp"
#include "lib/log.h"
#include "lib/mem.h"
#include <math.h>
#include <string.h>

namespace {
static void glb_write_word(StrBuf* out, uint32_t value) {
    for (unsigned i = 0; i < 4; i++) strbuf_append_char(out, (char)(value >> (i * 8)));
}

// reject values the JSON formatter would otherwise coerce or truncate.
static bool glb_json_value(ItemReader value, unsigned depth = 0) {
    if (depth >= 48) return false;
    if (value.isNull() || value.isBool() || value.isInt() || value.isUInt64() || value.isString()) return true;
    if (value.isFloat()) return isfinite(value.asFloat());
    if (value.getType() == LMD_TYPE_DECIMAL)
        return !decimal_item_is_nan(value.item()) && !decimal_item_is_infinite(value.item());
    if (value.isArray()) {
        ArrayReader array = value.asArray();
        for (int64_t i = 0; i < array.length(); i++) if (!glb_json_value(array.get(i), depth + 1)) return false;
        return true;
    }
    if (value.isMap()) {
        MapReader map = value.asMap(); auto values = map.values(); ItemReader child;
        while (values.next(&child)) if (!glb_json_value(child, depth + 1)) return false;
        return true;
    }
    if (value.getType() == LMD_TYPE_VMAP) {
        // Virtual maps expose the same object semantics but may contain non-JSON keys.
        return format_vmap_each(value.item().vmap, [&](Item key, Item child) {
            return is_text_type_id(get_type_id(key)) && glb_json_value(ItemReader(child.to_const()), depth + 1);
        });
    }
    return false;
}

static ItemReader glb_json_field(ItemReader object, const char* name) {
    if (object.isMap()) return object.asMap().get(name);
    Item found = ItemNull;
    if (object.getType() == LMD_TYPE_VMAP) {
        format_vmap_each(object.item().vmap, [&](Item key, Item value) {
            if (is_text_type_id(get_type_id(key)) && key.get_chars() && key.get_len() == strlen(name) &&
                !memcmp(key.get_chars(), name, key.get_len())) { found = value; return false; }
            return true;
        });
    }
    return ItemReader(found.to_const());
}

static bool glb_write_document(ElementReader document, StrBuf* out, const char** error) {
    auto fail = [&](const char* reason) { if (error) *error = reason; return false; };
    ItemReader json = document.get_attr("json");
    if ((!json.isMap() && json.getType() != LMD_TYPE_VMAP) || !glb_json_value(json))
        return fail("GLB document requires JSON-compatible data");
    const char* version = glb_json_field(glb_json_field(json, "asset"), "version").cstring();
    if (!version || strcmp(version, "2.0")) return fail("only glTF 2.0 is supported");
    ScopedFormatPool pool("format.glb-document");
    if (!pool.get()) return fail("GLB JSON allocation failed");
    JsonFormatOptions options = {true, 0};
    String* encoded = format_json_with_options(pool.get(), json.item(), &options);
    if (!encoded) return fail("GLB JSON formatting failed");
    size_t json_size = ((size_t)encoded->len + 3) & ~(size_t)3;
    size_t total = 20 + json_size; bool binary = false;
    for (int64_t i = 0; i < document.childCount(); i++) {
        ItemReader item = document.childAt(i);
        if (!item.isElement() || !item.asElement().hasTag("chunk")) return fail("invalid GLB chunk");
        ElementReader chunk = item.asElement(); ItemReader kind = chunk.get_attr("kind"), data = chunk.get_attr("data");
        if (!kind.isInt() || kind.asInt() < 0 || (uint64_t)kind.asInt() > UINT32_MAX ||
            (uint32_t)kind.asInt() == 0x4e4f534a) return fail("invalid GLB chunk kind");
        if ((uint32_t)kind.asInt() == 0x004e4942) {
            if (binary) return fail("duplicate GLB BIN chunk");
            if (i != 0) return fail("GLB BIN must be the second chunk");
            binary = true;
        }
        if (!data.isNull() && data.getType() != LMD_TYPE_BINARY) return fail("GLB chunk data must be binary");
        size_t size = data.isNull() ? 0 : binary_length(data.item().get_binary());
        if (size % 4 || total > UINT32_MAX - 8 || size > UINT32_MAX - 8 - total)
            return fail("invalid GLB chunk size");
        total += 8 + size;
    }
    if (total > UINT32_MAX) return fail("GLB exceeds 4 GiB");
    strbuf_append_str_n(out, "glTF", 4); glb_write_word(out, 2); glb_write_word(out, (uint32_t)total);
    glb_write_word(out, (uint32_t)json_size); glb_write_word(out, 0x4e4f534a);
    strbuf_append_str_n(out, encoded->chars, encoded->len);
    for (size_t i = encoded->len; i < json_size; i++) strbuf_append_char(out, ' ');
    for (int64_t i = 0; i < document.childCount(); i++) {
        ElementReader chunk = document.childAt(i).asElement(); ItemReader data = chunk.get_attr("data");
        size_t size = data.isNull() ? 0 : binary_length(data.item().get_binary());
        glb_write_word(out, (uint32_t)size); glb_write_word(out, (uint32_t)chunk.get_attr("kind").asInt());
        if (size) strbuf_append_str_n(out, (const char*)binary_data(data.item().get_binary()), size);
    }
    if (error) *error = nullptr;
    return true;
}

enum GltfPart { VIEWS, ACCESSORS, MESHES, MATERIALS, TEXTURES, IMAGES, SAMPLERS, LIGHTS, CAMERAS, ANIMATIONS, SKINS, PART_COUNT };
const char* PART_NAMES[PART_COUNT] = {"bufferViews", "accessors", "meshes", "materials", "textures", "images", "samplers", "", "cameras", "animations", "skins"};

struct GltfDefinition { const char* id; const char* tag; const void* element; };
struct GltfCache { const void* first; const void* second; int index; };
struct GltfImage { const char* source; int index; };
struct GltfMeshCache { const void* first; const void* second; int topology, index; };
struct GltfGeometry {
    const void* element; int position, normal, uv, color, indices, tangent, uv1;
    unsigned morph_count, morph_offset;
    int joints, weights; unsigned max_joint; int topology;
    // SH9: shader attributes, written back as application-specific `_NAME` semantics
    unsigned attribute_count = 0; int attributes[SCENE3D_SHADER_INPUT_LIMIT] = {};
    const char* attribute_names[SCENE3D_SHADER_INPUT_LIMIT] = {};
};
struct GltfNodeId { const char* id; int index; bool matrix; unsigned morph_count; };
struct GltfAnimationTarget { int node; const char* property; };
struct GltfNodeRef { const void* element; int index; Scene3dMatrix world; };
struct GltfPendingSkin { int node; const char* id; GltfGeometry geometry; int skin; Scene3dMatrix world; };
struct GltfWrittenSkin { const void* skeleton; int index; size_t bind_offset; };

struct GltfExport {
    StrBuf* bin = strbuf_new();
    StrBuf* parts[PART_COUNT];
    unsigned counts[PART_COUNT] = {};
    lam::ArrayList<StrBuf*> nodes;               // node JSON by index, filled after children
    lam::ArrayList<GltfDefinition> definitions;
    lam::ArrayList<GltfCache> materials, textures;
    lam::ArrayList<GltfImage> images;
    lam::ArrayList<GltfMeshCache> meshes;
    lam::ArrayList<GltfGeometry> geometries;
    lam::ArrayList<int> morph_position_accessors, morph_normal_accessors;
    lam::ArrayList<GltfNodeId> node_ids;
    lam::ArrayList<GltfNodeRef> node_refs;
    lam::ArrayList<GltfPendingSkin> pending_skins;
    lam::ArrayList<GltfWrittenSkin> written_skins;
    lam::ArrayList<const void*> animation_clips;
    bool binary_output = false;
    bool unlit = false, emissive_strength = false, lights_used = false, texture_transform = false;
    bool physical_extensions[SCENE_EXTENSION_COUNT]={};
    const char* error = nullptr;
    GltfExport() { for (auto& part : parts) part = strbuf_new(); }
    ~GltfExport() {
        strbuf_free(bin); for (auto& part : parts) strbuf_free(part);
        for (StrBuf* node : nodes) if (node) strbuf_free(node);
    }
    bool fail(const char* reason) { if (!error) error = reason; return false; }

    // ---- JSON and attribute helpers ----

    StrBuf* begin(GltfPart part, int* index) {
        StrBuf* out = parts[part]; if (counts[part]) strbuf_append_char(out, ',');
        *index = (int)counts[part]++; return out;
    }
    static void number(StrBuf* out, double value) {
        // integers print exactly; other values keep float32 precision.
        if (value == floor(value) && fabs(value) < 1e15) strbuf_append_format(out, "%.0f", value);
        else strbuf_append_format(out, "%.9g", value);
    }
    static void numbers(StrBuf* out, const double* values, unsigned count) {
        strbuf_append_char(out, '[');
        for (unsigned i = 0; i < count; i++) { if (i) strbuf_append_char(out, ','); number(out, values[i]); }
        strbuf_append_char(out, ']');
    }
    static void string(StrBuf* out, const char* value) { escape_append_json_string(out, value, strlen(value), true, false); }
    static const char* text(ElementReader e, const char* key) { return e.get_attr(key).cstring(); }
    static bool scalar(ItemReader value, double* out) {
        if (value.isInt()) { *out = (double)value.asInt(); return true; }
        if (value.isFloat()) { *out = value.asFloat(); return isfinite(*out); }
        return false;
    }
    bool attr_number(ElementReader e, const char* key, double fallback, double* out) {
        ItemReader value = e.get_attr(key);
        if (value.isNull()) { *out = fallback; return true; }
        return scalar(value, out) || fail("non-numeric scene attribute");
    }
    // a fixed-size numeric attribute; false (without failing) when it is absent
    bool vector(ElementReader e, const char* key, double* out, unsigned count, bool* present) {
        ItemReader value = e.get_attr(key); *present = !value.isNull();
        if (!*present) return true;
        if (!value.isArray() || value.asArray().length() != count) return fail("scene vector has the wrong component count");
        for (unsigned i = 0; i < count; i++) if (!scalar(value.asArray().get(i), &out[i])) return fail("scene vector component is not numeric");
        return true;
    }
    bool stream(ElementReader e, const char* key, lam::ArrayList<double>& out) { return stream(e.get_attr(key), out); }
    bool stream(ItemReader value, lam::ArrayList<double>& out) {
        out.clear();
        if (value.isNull()) return true;
        if (!value.isArray()) return fail("geometry stream is not an array");
        ArrayReader array = value.asArray();
        for (int64_t i = 0; i < array.length(); i++) { double n; if (!scalar(array.get(i), &n)) return fail("geometry stream value is not numeric"); out.append(n); }
        return true;
    }
    bool float_stream(const lam::ArrayList<double>& source, lam::ArrayList<float>& out) {
        for (double value : source) {
            float encoded = (float)value;
            if (!isfinite(encoded)) return fail("geometry value is outside float range");
            out.append(encoded);
        }
        return true;
    }
    // scene colors are sRGB hex; glTF factors are linear
    bool color(ElementReader e, const char* key, const char* fallback, double rgba[4]) {
        const char* value = text(e, key); if (!value) value = fallback;
        if (!strcmp(value, "transparent")) { rgba[0] = rgba[1] = rgba[2] = rgba[3] = 0; return true; }
        uint8_t r, g, b, a; if (!color_parse_hex(value, &r, &g, &b, &a)) return fail("invalid scene color");
        rgba[0] = color_srgb_to_linear(r / 255.0); rgba[1] = color_srgb_to_linear(g / 255.0);
        rgba[2] = color_srgb_to_linear(b / 255.0); rgba[3] = a / 255.0; return true;
    }

    // ---- definitions and buffers ----

    void collect(ElementReader e, unsigned depth = 0) {
        if (depth > 64) return;
        const char* id = text(e, "id");
        if (id && (e.hasTag("geometry") || e.hasTag("material") || e.hasTag("texture") || e.hasTag("skeleton"))) definitions.append({id, e.tagName(), e.element()});
        for (int64_t i = 0; i < e.childCount(); i++) { ItemReader child = e.childAt(i); if (child.isElement()) collect(child.asElement(), depth + 1); }
    }
    const void* definition(const char* id, const char* tag) {
        for (auto& d : definitions) if (!strcmp(d.id, id) && !strcmp(d.tag, tag)) return d.element;
        return nullptr;
    }
    // a referenced or inline child resource of `owner`
    bool resource(ElementReader owner, const char* key, const char* tag, ElementReader* out) {
        const char* reference = text(owner, key);
        if (reference) {
            const void* element = definition(reference, tag);
            if (!element) return fail("unresolved scene resource reference");
            *out = ElementReader((const Element*)element); return true;
        }
        *out = owner.findChildElement(tag); return out->isValid() || fail("mesh lacks geometry or material");
    }
    int buffer_view(const void* data, size_t bytes, int target = 0) {
        while (bin->length % 4) strbuf_append_char(bin, 0);
        int view; StrBuf* v = begin(VIEWS, &view);
        strbuf_append_format(v, "{\"buffer\":0,\"byteOffset\":%zu,\"byteLength\":%zu", bin->length, bytes);
        if (target) strbuf_append_format(v, ",\"target\":%d", target);
        strbuf_append_char(v, '}');
        strbuf_append_str_n(bin, (const char*)data, bytes);
        return view;
    }
    int accessor(const void* data, size_t bytes, unsigned count, unsigned component_type, const char* type,
        int target, const double* minimum = nullptr, const double* maximum = nullptr, unsigned components = 0) {
        int view = buffer_view(data, bytes, target);
        int index; StrBuf* a = begin(ACCESSORS, &index);
        strbuf_append_format(a, "{\"bufferView\":%d,\"componentType\":%u,\"count\":%u,\"type\":\"%s\"", view, component_type, count, type);
        if (minimum) { strbuf_append_str(a, ",\"min\":"); numbers(a, minimum, components); strbuf_append_str(a, ",\"max\":"); numbers(a, maximum, components); }
        strbuf_append_char(a, '}');
        return index;
    }
    int floats(const lam::ArrayList<float>& values, unsigned width, const char* type, bool bounds = false, int target = 34962) {
        unsigned count = (unsigned)(values.size() / width);
        double minimum[3] = {INFINITY, INFINITY, INFINITY}, maximum[3] = {-INFINITY, -INFINITY, -INFINITY};
        if (bounds) for (unsigned i = 0; i < count; i++) for (unsigned c = 0; c < width; c++) {
            minimum[c] = fmin(minimum[c], values[i * width + c]); maximum[c] = fmax(maximum[c], values[i * width + c]);
        }
        return accessor(values.data(), values.size() * sizeof(float), count, 5126, type, target,
            bounds ? minimum : nullptr, bounds ? maximum : nullptr, width);
    }

    // ---- geometry, materials and textures ----

    bool geometry(ElementReader e, int topology, GltfGeometry* out) {
        for (auto& g : geometries) if (g.element == e.element() && g.topology == topology) { *out = g; return true; }
        const char* type = text(e, "type");
        if (topology != SCENE_TRIANGLES && (!type || strcmp(type, "buffer")))
            return fail("point and line export requires buffer geometry");
        unsigned color_width=3;
        lam::ArrayList<float> positions, normals, uvs, uvs1, colors, tangents; lam::ArrayList<uint32_t> indices;
        if (type && (!strcmp(type, "box") || !strcmp(type, "plane"))) {
            double size[3] = {1, 1, 1}; bool present;
            if (!vector(e, "size", size, 3, &present)) return false;
            if (size[0] <= 0 || size[1] <= 0 || size[2] <= 0) return fail("invalid primitive size");
            bool box = !strcmp(type, "box"); unsigned vertices = box ? MESH_BOX_VERTICES : MESH_PLANE_VERTICES;
            float sizes[3] = {(float)size[0], (float)size[1], (float)size[2]};
            for (float value : sizes) if (!isfinite(value) || value <= 0) return fail("primitive size is outside float range");
            float p[MESH_BOX_VERTICES * 3], n[MESH_BOX_VERTICES * 3], t[MESH_BOX_VERTICES * 2]; uint32_t ix[MESH_BOX_INDICES];
            mesh_primitive(box, sizes, p, n, t, ix);
            for (unsigned i = 0; i < vertices * 3; i++) { positions.append(p[i]); normals.append(n[i]); }
            for (unsigned i = 0; i < vertices * 2; i++) uvs.append(t[i]);
            for (unsigned i = 0; i < (box ? MESH_BOX_INDICES : MESH_PLANE_INDICES); i++) indices.append(ix[i]);
        } else if (type && !strcmp(type, "buffer")) {
            lam::ArrayList<double> pv, nv, uv, uv1, cv, tv, iv;
            if (!stream(e, "positions", pv) || !stream(e, "normals", nv) || !stream(e, "uvs", uv) ||
                !stream(e, "uvs1", uv1) || !stream(e, "colors", cv) || !stream(e, "tangents", tv) || !stream(e, "indices", iv)) return false;
            size_t vertices = pv.size() / 3;
            size_t count = iv.size() ? iv.size() : vertices;
            bool invalid_topology = topology == SCENE_TRIANGLES ? count % 3 != 0 :
                topology == SCENE_SEGMENTS ? count < 2 || count % 2 != 0 : topology == SCENE_LINE ? count < 2 : false;
            if (!pv.size() || pv.size() % 3 || (nv.size() && nv.size() != pv.size()) || (uv.size() && uv.size() != vertices * 2) ||
                (uv1.size() && uv1.size() != vertices * 2) || (cv.size() && cv.size() != pv.size() && cv.size() != vertices * 4) || (tv.size() && tv.size() != vertices * 4) ||
                invalid_topology) return fail("invalid geometry component counts");
            if (topology != SCENE_TRIANGLES && (uv.size() || uv1.size() || tv.size() ||
                !e.get_attr("point-sizes").isNull() ||
                !e.get_attr("skin-indices").isNull() || !e.get_attr("skin-weights").isNull() ||
                !e.get_attr("morph-positions").isNull() || !e.get_attr("morph-normals").isNull()))
                return fail("point and line export does not preserve UVs, tangents, per-vertex sizes or deformation");
            // both sides keep the bitangent toward the image's top, so the handedness carries over unchanged
            if (!float_stream(tv,tangents) || !float_stream(pv,positions) || !float_stream(nv,normals) ||
                !float_stream(uv,uvs) || !float_stream(uv1,uvs1)) return false;
            if(cv.size()==vertices*4) color_width=4;
            for (size_t i=0;i<cv.size();i++) {
                double v=cv[i];if(v<0||v>1) return fail("vertex color out of range");
                colors.append((float)(i%color_width==3?v:color_srgb_to_linear(v)));
            }
            for (double v : iv) { if (v < 0 || v >= vertices || floor(v) != v) return fail("geometry index out of bounds"); indices.append((uint32_t)v); }
            if (normals.empty() && topology == SCENE_TRIANGLES) {
                // the renderer smooths buffer geometry without normals; export the same normals.
                for (size_t i = 0; i < positions.size(); i++) normals.append(0);
                mesh_accumulate_normals(positions.data(), indices.size() ? indices.data() : nullptr,
                    (unsigned)(indices.size() ? indices.size() : vertices), normals.data());
            }
            for (size_t i = 0; i < vertices && normals.size(); i++) {
                float* n = normals.data() + i * 3;
                // accumulate in double so finite float32 normals cannot overflow their length.
                double length = sqrt((double)n[0] * n[0] + (double)n[1] * n[1] + (double)n[2] * n[2]);
                if (!isfinite(length) || !(length > 0)) return fail("degenerate geometry normals");
                for (unsigned c = 0; c < 3; c++) n[c] = (float)(n[c] / length);
            }
        } else return fail("unknown geometry type");
        // native raster UVs start at the lower left; glTF image UVs start at the top.
        for(auto* stream:{&uvs,&uvs1}) for(size_t i=1;i<stream->size();i+=2) (*stream)[i]=1-(*stream)[i];
        GltfGeometry g = {e.element(), -1, -1, -1, -1, -1, -1, -1, 0, 0, -1, -1, 0, topology};
        g.position = floats(positions, 3, "VEC3", true);
        if (normals.size()) g.normal = floats(normals, 3, "VEC3");
        if (uvs.size()) g.uv = floats(uvs, 2, "VEC2");
        if (uvs1.size()) g.uv1 = floats(uvs1, 2, "VEC2");
        if (colors.size()) g.color = floats(colors, color_width, color_width==4?"VEC4":"VEC3");
        if (tangents.size()) g.tangent = floats(tangents, 4, "VEC4");
        ItemReader attributes = e.get_attr("attributes");
        if (!attributes.isNull()) {
            if (!attributes.isMap() || !type || strcmp(type, "buffer") || topology != SCENE_TRIANGLES ||
                attributes.asMap().size() > SCENE3D_SHADER_INPUT_LIMIT)
                return fail("geometry attributes need a triangle buffer geometry and at most 6 streams");
            static const char* widths[] = {"SCALAR", "VEC2", "VEC3", "VEC4"};
            MapReader map = attributes.asMap(); auto entries = map.entries(); const char* name; ItemReader value;
            size_t vertices = positions.size() / 3;
            while (entries.next(&name, &value)) {
                lam::ArrayList<double> values; lam::ArrayList<float> encoded;
                if (!stream(value, values) || !float_stream(values, encoded)) return false;
                size_t width = vertices ? values.size() / vertices : 0;
                bool identifier = *name && !isdigit((unsigned char)*name);
                for (const char* c = name; identifier && *c; c++) identifier = isalnum((unsigned char)*c) || *c == '_';
                if (!identifier || width < 1 || width > 4 || values.size() != width * vertices)
                    return fail("a geometry attribute needs 1 to 4 numbers per vertex under a GLSL name");
                g.attributes[g.attribute_count] = floats(encoded, (unsigned)width, widths[width - 1]);
                g.attribute_names[g.attribute_count++] = name;
            }
        }
        lam::ArrayList<double> joint_values,weight_values;
        if(!stream(e,"skin-indices",joint_values)||!stream(e,"skin-weights",weight_values)) return false;
        if(!e.get_attr("skin-indices").isNull() || !e.get_attr("skin-weights").isNull()) {
            size_t vertices=positions.size()/3;
            if(!type || strcmp(type,"buffer") || joint_values.size()!=vertices*4 || weight_values.size()!=vertices*4)
                return fail("invalid skin attribute component counts");
            lam::ArrayList<uint16_t> joints;lam::ArrayList<float> weights;
            for(size_t v=0;v<vertices;v++) {
                double total=0;
                for(unsigned c=0;c<4;c++) {
                    double j=joint_values[v*4+c],w=weight_values[v*4+c];
                    if(j<0 || j>=SCENE3D_SKIN_BONE_LIMIT || floor(j)!=j || w<0 || w>1) return fail("invalid skin joint or weight");
                    unsigned joint=(unsigned)j;g.max_joint=joint>g.max_joint?joint:g.max_joint;
                    joints.append((uint16_t)joint);weights.append((float)w);total+=w;
                }
                if(fabs(total-1)>0.00001) return fail("skin weights must sum to one");
            }
            g.joints=accessor(joints.data(),joints.size()*sizeof(uint16_t),(unsigned)vertices,5123,"VEC4",34962);
            g.weights=floats(weights,4,"VEC4");
        }
        lam::ArrayList<double> morph, morph_normals;
        if (!stream(e,"morph-positions",morph)||!stream(e,"morph-normals",morph_normals)) return false;
        if (!e.get_attr("morph-positions").isNull() || !e.get_attr("morph-normals").isNull()) {
            if (!type || strcmp(type,"buffer") || !morph.size() || morph.size()%positions.size() ||
                    (morph_normals.size() && morph_normals.size()!=morph.size()))
                return fail("invalid morph target component counts");
            if (morph_position_accessors.size()>UINT32_MAX ||
                    morph.size()/positions.size()>UINT32_MAX-morph_position_accessors.size())
                return fail("morph target accessor count exceeds glTF limits");
            g.morph_count=(unsigned)(morph.size()/positions.size());
            // Geometry records store offsets into export-owned arrays so cached copies stay valid.
            g.morph_offset=(unsigned)morph_position_accessors.size();
            for(unsigned t=0;t<g.morph_count;t++) {
                lam::ArrayList<float> position_delta,normal_delta;
                for(size_t i=0;i<positions.size();i++) {
                    double n=morph[t*positions.size()+i];if(!isfinite((float)n)) return fail("morph target is outside float range");
                    position_delta.append((float)n);
                    if(morph_normals.size()) {
                        n=morph_normals[t*positions.size()+i];if(!isfinite((float)n)) return fail("morph target is outside float range");
                        normal_delta.append((float)n);
                    }
                }
                morph_position_accessors.append(floats(position_delta,3,"VEC3",true));
                morph_normal_accessors.append(normal_delta.size()?floats(normal_delta,3,"VEC3"):-1);
            }
        }
        if (indices.size()) {
            size_t vertices = positions.size() / 3;
            if (vertices <= 65535) {
                lam::ArrayList<uint16_t> narrow; for (uint32_t i : indices) narrow.append((uint16_t)i);
                g.indices = accessor(narrow.data(), narrow.size() * 2, (unsigned)narrow.size(), 5123, "SCALAR", 34963);
            } else g.indices = accessor(indices.data(), indices.size() * 4, (unsigned)indices.size(), 5125, "SCALAR", 34963);
        }
        geometries.append(g); *out = g; return true;
    }
    int image_for_source(const char* source) {
        for (const auto& image : images) {
            if (image.source == source || !strcmp(image.source, source)) return image.index;
        }
        int image; StrBuf* im = begin(IMAGES, &image);
        if (binary_output && is_data_uri(source)) {
            char mime[128]; size_t length = 0;
            uint8_t* bytes = parse_data_uri(source, mime, sizeof(mime), &length);
            if (!bytes || !length) { if (bytes) mem_free(bytes); fail("invalid embedded texture data URI"); return -1; }
            // a GLB image bufferView requires a core image MIME type.
            if (!strcmp(mime, "image/png") || !strcmp(mime, "image/jpeg")) {
                int view = buffer_view(bytes, length);
                strbuf_append_format(im, "{\"bufferView\":%d,\"mimeType\":", view);
                string(im, mime); strbuf_append_char(im, '}');
            } else { strbuf_append_str(im, "{\"uri\":"); string(im, source); strbuf_append_char(im, '}'); }
            mem_free(bytes);
        } else { strbuf_append_str(im, "{\"uri\":"); string(im, source); strbuf_append_char(im, '}'); }
        if (!images.append({source, image})) { fail("texture image cache allocation failed"); return -1; }
        return image;
    }
    int texture(ElementReader e) {
        for (auto& t : textures) if (t.first == e.element()) return t.index;
        const char* source = text(e, "src");
        if (!source || !*source) { fail("texture requires a source"); return -1; }
        const int image = image_for_source(source);
        if (image < 0) return -1;
        const char* keys[] = {"wrapS", "wrapT", "minFilter", "magFilter"}; const char* attrs[] = {"wrap-s", "wrap-t", "min-filter", "mag-filter"};
        int sampler = -1; StrBuf* fields = strbuf_new();
        for (unsigned k = 0; k < 4; k++) {
            double value; if (!attr_number(e, attrs[k], -1, &value)) { strbuf_free(fields); return -1; }
            if (value < 0) continue;
            strbuf_append_format(fields, "%s\"%s\":%.0f", fields->length ? "," : "", keys[k], value);
        }
        if (fields->length) { StrBuf* s = begin(SAMPLERS, &sampler); strbuf_append_format(s, "{%s}", fields->str); }
        strbuf_free(fields);
        int index; StrBuf* t = begin(TEXTURES, &index);
        strbuf_append_format(t, "{\"source\":%d", image);
        if (sampler >= 0) strbuf_append_format(t, ",\"sampler\":%d", sampler);
        strbuf_append_char(t, '}');
        textures.append({e.element(), nullptr, index}); return index;
    }
    // every material slot emits the coordinates of its own textureInfo.
    bool texture_info(StrBuf* out,int index,const char* extra=nullptr,double value=0) {
        const void* element=nullptr;for(auto& t:textures) if(t.index==index) element=t.first;
        if(!element) return fail("missing textureInfo source");
        ElementReader e((const Element*)element);double set,m[6]={1,0,0,0,1,0};bool present;
        if(!attr_number(e,"uv-set",0,&set)||set<0||set>1||floor(set)!=set||!vector(e,"uv-transform",m,6,&present)) return fail("invalid texture coordinates");
        strbuf_append_format(out,"{\"index\":%d",index);
        if(set!=0) strbuf_append_format(out,",\"texCoord\":%.0f",set);
        if(extra) {strbuf_append_format(out,",\"%s\":",extra);number(out,value);}
        if(present) {
            mesh_uv_flip_origin(m);
            double sx=hypot(m[0],m[3]),angle=sx>0?atan2(m[3],m[0]):atan2(-m[1],m[4]);
            double sy=sx>0?(m[0]*m[4]-m[1]*m[3])/sx:hypot(m[1],m[4]);
            double c=cos(angle),sn=sin(angle),tolerance=1e-6*fmax(1,fmax(sx,fabs(sy)));
            if(fabs(m[0]-c*sx)>tolerance||fabs(m[3]-sn*sx)>tolerance||fabs(m[1]+sn*sy)>tolerance||fabs(m[4]-c*sy)>tolerance)
                return fail("glTF texture transforms cannot represent affine shear");
            double offset[]={m[2],m[5]},scale[]={sx,sy};
            strbuf_append_str(out,",\"extensions\":{\"KHR_texture_transform\":{\"offset\":");numbers(out,offset,2);
            strbuf_append_str(out,",\"scale\":");numbers(out,scale,2);strbuf_append_str(out,",\"rotation\":");number(out,angle);
            strbuf_append_str(out,"}}");texture_transform=true;
        }
        strbuf_append_char(out,'}');return true;
    }
    int material(ElementReader e) {
        for (auto& m : materials) if (m.first == e.element()) return m.index;
        const char* type = text(e, "type");
        if (!type || (strcmp(type, "basic") && strcmp(type, "lambert") && strcmp(type, "standard") && strcmp(type, "physical"))) { fail("unknown material type"); return -1; }
        // The scene projection omits MToon extension data; use the retained document for lossless export.
        ItemReader toon=e.get_attr("mtoon");
        bool toon_fields=!toon.isNull() && (!toon.isBool() || toon.asBool());
        toon_fields|=!e.get_attr("mtoon-zwrite").isNull() || !e.get_attr("mtoon-queue").isNull() ||
            !e.get_attr("mtoon-outline-mode").isNull();
        for(const auto& spec:scene3d_mtoon_specs) toon_fields|=!e.get_attr(spec.attribute).isNull();
        for(const auto& spec:scene3d_mtoon_colors) toon_fields|=!e.get_attr(spec.attribute).isNull();
        for(const auto& spec:scene3d_map_specs) if(spec.owner==SCENE_MAP_TOON) toon_fields|=!e.get_attr(spec.attribute).isNull();
        if (toon_fields) {
            fail("MToon scene materials require retained-document export"); return -1;
        }
        for(const auto& spec:scene3d_outdoor_specs) if(!e.get_attr(spec.attribute).isNull()) {fail("outdoor material effects are not exported");return -1;}
        if(!e.get_attr("foliage-color").isNull()) {fail("outdoor material effects are not exported");return -1;}
        bool physical=!strcmp(type,"physical");
        // Lambert shading is a fully rough dielectric; a standard material carries its own factors
        double metalness = 0, roughness = 1;
        if ((!strcmp(type, "standard")||physical) && (!attr_number(e, "metalness", 0, &metalness) || !attr_number(e, "roughness", 1, &roughness))) return -1;
        if (e.get_attr("depth_only").isBool() && e.get_attr("depth_only").asBool()) { fail("depth-only materials are not exported"); return -1; }
        double rgba[4], opacity, emissive[4], intensity;
        if (!color(e, "color", "#ffffff", rgba) || !attr_number(e, "opacity", 1, &opacity) ||
            !color(e, "emissive", "#000000", emissive) || !attr_number(e, "emissive-intensity", 1, &intensity)) return -1;
        rgba[3] *= opacity;
        int texture_index = -1;
        if (text(e, "texture")) {
            const void* definition_element = definition(text(e, "texture"), "texture");
            if (!definition_element) { fail("unresolved texture reference"); return -1; }
            texture_index = texture(ElementReader((const Element*)definition_element));
        } else if (e.findChildElement("texture").isValid()) texture_index = texture(e.findChildElement("texture"));
        int maps[SCENE_MAP_COUNT];for(int& index:maps) index=-1;maps[SCENE_MAP_BASE]=texture_index;
        for(unsigned slot=1;slot<SCENE_MAP_COUNT&&!error;slot++) {
            const auto& spec=scene3d_map_specs[slot];const char* reference=text(e,spec.attribute);if(!reference) continue;
            if(slot>=SCENE_MAP_CLEARCOAT&&!physical) {fail("extension maps require a physical material");return -1;}
            const void* source=definition(reference,"texture");if(!source) {fail("unresolved texture reference");return -1;}
            maps[slot]=texture(ElementReader((const Element*)source));
        }
        double physical_values[SCENE_PHYSICAL_COUNT],physical_colors[SCENE_PHYSICAL_COLORS][4];
        for(unsigned i=0;i<SCENE_PHYSICAL_COUNT;i++) {
            const auto& spec=scene3d_physical_specs[i];double* value=&physical_values[i];
            if((!physical&&!e.get_attr(spec.attribute).isNull())||!attr_number(e,spec.attribute,spec.fallback,value)||
                !scene3d_physical_valid(spec,*value,!e.get_attr(spec.attribute).isNull())) {fail("invalid physical material factor");return -1;}
        }
        for(unsigned i=0;i<SCENE_PHYSICAL_COLORS;i++) {
            const auto& spec=scene3d_physical_colors[i];
            if((!physical&&!e.get_attr(spec.attribute).isNull())||!color(e,spec.attribute,spec.fallback,physical_colors[i])) {fail("invalid physical material color");return -1;}
        }
        double normal_scale, occlusion_strength, cutoff;
        if (!attr_number(e, "normal-scale", 1, &normal_scale) || !attr_number(e, "occlusion-strength", 1, &occlusion_strength) ||
            !attr_number(e, "alpha-cutoff", .5, &cutoff)) return -1;
        if (error) return -1;
        // without an explicit mode, scene materials blend when their factor or flag is transparent.
        const char* alpha = text(e, "alpha-mode");
        bool blend = alpha ? !strcmp(alpha, "blend") : rgba[3] < 1 || (e.get_attr("transparent").isBool() && e.get_attr("transparent").asBool());
        bool mask = alpha && !strcmp(alpha, "mask");
        // glTF alpha coverage is independent of the physical transmission factor.
        const char* side = text(e, "side");
        int index; StrBuf* m = begin(MATERIALS, &index);
        strbuf_append_str(m, "{");
        if (text(e, "name")) { strbuf_append_str(m, "\"name\":"); string(m, text(e, "name")); strbuf_append_char(m, ','); }
        strbuf_append_str(m, "\"pbrMetallicRoughness\":{\"baseColorFactor\":"); numbers(m, rgba, 4);
        if (texture_index >= 0) {strbuf_append_str(m, ",\"baseColorTexture\":");if(!texture_info(m,texture_index)) return -1;}
        strbuf_append_str(m, ",\"metallicFactor\":"); number(m, metalness);
        strbuf_append_str(m, ",\"roughnessFactor\":"); number(m, roughness);
        if (maps[SCENE_MAP_METAL_ROUGH] >= 0) {strbuf_append_str(m, ",\"metallicRoughnessTexture\":");if(!texture_info(m,maps[SCENE_MAP_METAL_ROUGH])) return -1;}
        strbuf_append_char(m, '}');
        const char* map_names[]={"normalTexture","occlusionTexture","emissiveTexture"};
        const char* extras[]={"scale","strength",nullptr};double values[]={normal_scale,occlusion_strength,0};
        for(unsigned i=0;i<3;i++) if(maps[SCENE_MAP_NORMAL+i]>=0) {
            strbuf_append_format(m,",\"%s\":",map_names[i]);if(!texture_info(m,maps[SCENE_MAP_NORMAL+i],extras[i],values[i])) return -1;
        }
        if (blend) strbuf_append_str(m, ",\"alphaMode\":\"BLEND\"");
        if (mask) { strbuf_append_str(m, ",\"alphaMode\":\"MASK\",\"alphaCutoff\":"); number(m, cutoff); }
        // glTF has no back-only culling; a back-side material is exported double-sided.
        if (side && strcmp(side, "front")) strbuf_append_str(m, ",\"doubleSided\":true");
        bool emits = emissive[0] > 0 || emissive[1] > 0 || emissive[2] > 0;
        if (emits && intensity > 0) {
            // factors stay within [0,1]; brighter emission moves into the strength extension.
            double scale = intensity <= 1 ? intensity : 1, factor[3] = {emissive[0] * scale, emissive[1] * scale, emissive[2] * scale};
            strbuf_append_str(m, ",\"emissiveFactor\":"); numbers(m, factor, 3);
        }
        bool strength = emits && intensity > 1, is_unlit = !strcmp(type, "basic");
        if (strength || is_unlit || physical) {
            strbuf_append_str(m, ",\"extensions\":{");
            if (is_unlit) strbuf_append_str(m, "\"KHR_materials_unlit\":{}");
            if (strength) { strbuf_append_format(m, "%s\"KHR_materials_emissive_strength\":{\"emissiveStrength\":", is_unlit ? "," : ""); number(m, intensity); strbuf_append_char(m, '}'); }
            if(physical) for(unsigned extension=0;extension<SCENE_EXTENSION_COUNT;extension++) {
                const auto& owner=scene3d_extension_specs[extension];bool authored=owner.owner==SCENE_MAP_COAT||owner.owner==SCENE_MAP_SHEEN;
                for(const auto& spec:scene3d_physical_specs) if(spec.owner==owner.owner&&!e.get_attr(spec.attribute).isNull()) authored=true;
                for(const auto& spec:scene3d_physical_colors) if(spec.owner==owner.owner&&!e.get_attr(spec.attribute).isNull()) authored=true;
                for(unsigned slot=SCENE_MAP_CLEARCOAT;slot<SCENE_MAP_COUNT;slot++) if(scene3d_map_specs[slot].owner==owner.owner&&maps[slot]>=0) authored=true;
                if(!authored) continue;
                strbuf_append_format(m,"%s\"%s\":{",strength||is_unlit||extension?",":"",owner.name);bool comma=false;
                for(unsigned i=0;i<SCENE_PHYSICAL_COUNT;i++) {
                    const auto& spec=scene3d_physical_specs[i];if(spec.owner!=owner.owner||!spec.gltf||(spec.range==SCENE_DISTANCE&&physical_values[i]==0)) continue;
                    strbuf_append_format(m,"%s\"%s\":",comma?",":"",spec.gltf);number(m,physical_values[i]);comma=true;
                }
                for(unsigned i=0;i<SCENE_PHYSICAL_COLORS;i++) {
                    const auto& spec=scene3d_physical_colors[i];if(spec.owner!=owner.owner) continue;
                    double rgb[3];for(unsigned c=0;c<3;c++) rgb[c]=physical_colors[i][c]*(spec.factor<0?1:physical_values[spec.factor]);
                    strbuf_append_format(m,"%s\"%s\":",comma?",":"",spec.gltf);numbers(m,rgb,3);comma=true;
                }
                for(unsigned slot=SCENE_MAP_CLEARCOAT;slot<SCENE_MAP_COUNT;slot++) {
                    const auto& spec=scene3d_map_specs[slot];if(spec.owner!=owner.owner||maps[slot]<0) continue;
                    strbuf_append_format(m,"%s\"%s\":",comma?",":"",spec.gltf);
                    if(!texture_info(m,maps[slot],slot==SCENE_MAP_CLEARCOAT_NORMAL?"scale":nullptr,physical_values[SCENE_COAT_NORMAL_SCALE])) return -1;
                    comma=true;
                }
                strbuf_append_char(m,'}');physical_extensions[extension]=true;
            }
            strbuf_append_char(m, '}');
        }
        strbuf_append_char(m, '}');
        unlit |= is_unlit; emissive_strength |= strength;
        materials.append({e.element(), nullptr, index}); return index;
    }
    int mesh(ElementReader e, int topology, GltfGeometry* result_geometry) {
        ElementReader geometry_element, material_element;
        if (!resource(e, "geometry", "geometry", &geometry_element) || !resource(e, "material", "material", &material_element)) return -1;
        if (topology != SCENE_TRIANGLES) {
            const char* kind = text(material_element, "type");
            bool maps = !material_element.get_attr("texture").isNull() || material_element.findChildElement("texture").isValid();
            for (const auto& spec : scene3d_map_specs) maps |= !material_element.get_attr(spec.attribute).isNull();
            if (!kind || strcmp(kind, "basic") || maps || !material_element.get_attr("emissive").isNull()) {
                fail("point and line styling requires an untextured basic material"); return -1;
            }
        }
        GltfGeometry g; if (!geometry(geometry_element, topology, &g)) return -1;
        *result_geometry=g;
        for (auto& m : meshes) if (m.first == geometry_element.element() && m.second == material_element.element() && m.topology == topology) return m.index;
        int material_index = material(material_element); if (material_index < 0) return -1;
        int index; StrBuf* out = begin(MESHES, &index);
        strbuf_append_format(out, "{\"primitives\":[{\"attributes\":{\"POSITION\":%d", g.position);
        if (g.normal >= 0) strbuf_append_format(out, ",\"NORMAL\":%d", g.normal);
        if (g.uv >= 0) strbuf_append_format(out, ",\"TEXCOORD_0\":%d", g.uv);
        if (g.uv1 >= 0) strbuf_append_format(out, ",\"TEXCOORD_1\":%d", g.uv1);
        if (g.color >= 0) strbuf_append_format(out, ",\"COLOR_0\":%d", g.color);
        if (g.tangent >= 0) strbuf_append_format(out, ",\"TANGENT\":%d", g.tangent);
        if (g.joints >= 0) strbuf_append_format(out, ",\"JOINTS_0\":%d,\"WEIGHTS_0\":%d", g.joints,g.weights);
        for (unsigned i = 0; i < g.attribute_count; i++)
            strbuf_append_format(out, ",\"_%s\":%d", g.attribute_names[i], g.attributes[i]);
        strbuf_append_char(out, '}');
        if (g.indices >= 0) strbuf_append_format(out, ",\"indices\":%d", g.indices);
        strbuf_append_format(out, ",\"material\":%d", material_index);
        if (topology != SCENE_TRIANGLES) strbuf_append_format(out, ",\"mode\":%d",
            topology == SCENE_POINTS ? 0 : topology == SCENE_SEGMENTS ? 1 : 3);
        if(g.morph_count) {
            strbuf_append_str(out,",\"targets\":[");
            for(unsigned t=0;t<g.morph_count;t++) {
                unsigned target=g.morph_offset+t;
                strbuf_append_format(out,"%s{\"POSITION\":%d",t?",":"",morph_position_accessors[target]);
                if(morph_normal_accessors[target]>=0) strbuf_append_format(out,",\"NORMAL\":%d",morph_normal_accessors[target]);
                strbuf_append_char(out,'}');
            }
            strbuf_append_char(out,']');
        }
        strbuf_append_str(out,"}]}");
        meshes.append({geometry_element.element(), material_element.element(), topology, index}); return index;
    }

    // ---- nodes ----

    // rotation whose -Z axis points from eye to target, with +Y toward up
    static bool look_at(const double* eye, const double* target, const double* up, double* q) {
        double z[3] = {eye[0] - target[0], eye[1] - target[1], eye[2] - target[2]};
        double zl = sqrt(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]); if (!(zl > 0)) return false;
        for (double& c : z) c /= zl;
        double x[3] = {up[1] * z[2] - up[2] * z[1], up[2] * z[0] - up[0] * z[2], up[0] * z[1] - up[1] * z[0]};
        double xl = sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]); if (!(xl > 1e-12)) return false;
        for (double& c : x) c /= xl;
        double y[3] = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0]};
        // columns x, y, z form the rotation matrix m[row][column]
        double m00 = x[0], m01 = y[0], m02 = z[0], m10 = x[1], m11 = y[1], m12 = z[1], m20 = x[2], m21 = y[2], m22 = z[2];
        double trace = m00 + m11 + m22;
        if (trace > 0) { double s = sqrt(trace + 1) * 2; q[3] = s / 4; q[0] = (m21 - m12) / s; q[1] = (m02 - m20) / s; q[2] = (m10 - m01) / s; }
        else if (m00 > m11 && m00 > m22) { double s = sqrt(1 + m00 - m11 - m22) * 2; q[3] = (m21 - m12) / s; q[0] = s / 4; q[1] = (m01 + m10) / s; q[2] = (m02 + m20) / s; }
        else if (m11 > m22) { double s = sqrt(1 + m11 - m00 - m22) * 2; q[3] = (m02 - m20) / s; q[0] = (m01 + m10) / s; q[1] = s / 4; q[2] = (m12 + m21) / s; }
        else { double s = sqrt(1 + m22 - m00 - m11) * 2; q[3] = (m10 - m01) / s; q[0] = (m02 + m20) / s; q[1] = (m12 + m21) / s; q[2] = s / 4; }
        return true;
    }
    // node TRS/matrix; `aim` replaces the rotation with a look-at toward the element's target
    bool transform(ElementReader e, StrBuf* out, bool aim, bool camera, Scene3dMatrix* local) {
        double matrix[16], position[3] = {0, 0, 0}, rotation[3] = {0, 0, 0}, quaternion[4], scale[3] = {1, 1, 1};
        bool has_matrix, has_position, has_rotation, has_quaternion, has_scale;
        if (!vector(e, "matrix", matrix, 16, &has_matrix) || !vector(e, "position", position, 3, &has_position) ||
            !vector(e, "rotation", rotation, 3, &has_rotation) || !vector(e, "quaternion", quaternion, 4, &has_quaternion) ||
            !vector(e, "scale", scale, 3, &has_scale)) return false;
        if (has_matrix && (has_position || has_rotation || has_quaternion || has_scale)) return fail("matrix and TRS transforms are exclusive");
        *local = scene3d_identity();
        if (aim) {
            double target[3] = {0, 0, 0}, up[3] = {0, 1, 0}; bool has_target, has_up;
            if (!vector(e, "target", target, 3, &has_target) || !vector(e, "up", up, 3, &has_up)) return false;
            if (camera && !has_target) aim = false;
            else {
                if (has_matrix) for (unsigned c = 0; c < 3; c++) position[c] = matrix[12 + c];
                // a light pointing straight up or down takes +Z as its up vector instead.
                double alternative[3] = {0, 0, 1};
                if (!look_at(position, target, up, quaternion) && (camera || !look_at(position, target, alternative, quaternion)))
                    return fail("light or camera orientation is degenerate");
                strbuf_append_str(out, ",\"translation\":"); numbers(out, position, 3);
                strbuf_append_str(out, ",\"rotation\":"); numbers(out, quaternion, 4);
                return true;
            }
        }
        if (has_matrix) {
            for (unsigned i=0;i<16;i++) {
                local->v[i]=(float)matrix[i];
                if(!isfinite(local->v[i])) return fail("node matrix is outside float range");
            }
            strbuf_append_str(out, ",\"matrix\":"); numbers(out, matrix, 16); return true;
        }
        if (has_position) { strbuf_append_str(out, ",\"translation\":"); numbers(out, position, 3); }
        bool authored_quaternion=has_quaternion;double source_quaternion[4]={};
        if (authored_quaternion) for(unsigned i=0;i<4;i++) source_quaternion[i]=(float)quaternion[i];
        if (has_rotation && !has_quaternion) {
            // Euler XYZ, R = Rx * Ry * Rz, as the renderer composes it.
            double cx = cos(rotation[0] / 2), sx = sin(rotation[0] / 2), cy = cos(rotation[1] / 2), sy = sin(rotation[1] / 2);
            double cz = cos(rotation[2] / 2), sz = sin(rotation[2] / 2);
            quaternion[0] = sx * cy * cz + cx * sy * sz; quaternion[1] = cx * sy * cz - sx * cy * sz;
            quaternion[2] = cx * cy * sz + sx * sy * cz; quaternion[3] = cx * cy * cz - sx * sy * sz;
            has_quaternion = true;
        } else if (has_quaternion) {
            double length = sqrt(quaternion[0] * quaternion[0] + quaternion[1] * quaternion[1] + quaternion[2] * quaternion[2] + quaternion[3] * quaternion[3]);
            if (!(length > 0)) return fail("zero node quaternion");
            for (double& c : quaternion) c /= length;
        }
        if (has_quaternion) { strbuf_append_str(out, ",\"rotation\":"); numbers(out, quaternion, 4); }
        if (has_scale) { strbuf_append_str(out, ",\"scale\":"); numbers(out, scale, 3); }
        Scene3dVec p={(float)position[0],(float)position[1],(float)position[2]};
        Scene3dVec s={(float)scale[0],(float)scale[1],(float)scale[2]};
        if (authored_quaternion) {
            double rotation_matrix[16];
            if (!animation_quaternion_matrix(source_quaternion,rotation_matrix)) return fail("invalid node quaternion");
            *local=scene3d_rotation_matrix(rotation_matrix,p,s);
        } else {
            Scene3dVec r={(float)rotation[0],(float)rotation[1],(float)rotation[2]};
            *local=scene3d_transform(p,r,s);
        }
        for(float component:local->v) if(!isfinite(component)) return fail("node transform is outside float range");
        return true;
    }
    int light(ElementReader e) {
        const char* type = text(e, "type");
        if (!type || (strcmp(type, "directional") && strcmp(type, "point") && strcmp(type, "spot"))) { fail("invalid light type"); return -1; }
        double rgba[4], intensity, distance, angle, penumbra;
        if (!color(e, "color", "#ffffff", rgba) || !attr_number(e, "intensity", 1, &intensity) || !attr_number(e, "distance", 0, &distance) ||
            !attr_number(e, "angle", M_PI / 3, &angle) || !attr_number(e, "penumbra", 0, &penumbra)) return -1;
        int index; StrBuf* out = begin(LIGHTS, &index);
        strbuf_append_format(out, "{\"type\":\"%s\",\"color\":", type); numbers(out, rgba, 3);
        // native intensities carry the π of the physical convention (SP1); glTF's are physical
        strbuf_append_str(out, ",\"intensity\":"); number(out, intensity * M_PI);
        if (distance > 0 && strcmp(type, "directional")) { strbuf_append_str(out, ",\"range\":"); number(out, distance); }
        if (!strcmp(type, "spot")) {
            // glTF requires the inner cone to be strictly narrower than the outer cone.
            double inner = fmin(angle * (1 - penumbra), angle * (1 - 1e-6));
            strbuf_append_str(out, ",\"spot\":{\"innerConeAngle\":"); number(out, inner);
            strbuf_append_str(out, ",\"outerConeAngle\":"); number(out, angle); strbuf_append_char(out, '}');
        }
        strbuf_append_char(out, '}'); lights_used = true; return index;
    }
    int camera(ElementReader e) {
        const char* type = text(e, "type"); double fov, near_plane, far_plane, aspect, view_height;
        if (!attr_number(e, "fov", 50, &fov) || !attr_number(e, "near", .1, &near_plane) || !attr_number(e, "far", 1000, &far_plane) ||
            !attr_number(e, "aspect", 0, &aspect) || !attr_number(e, "view_height", 4, &view_height)) return -1;
        bool orthographic = type && !strcmp(type, "orthographic");
        ItemReader flag=e.get_attr("infinite-far");bool infinite=flag.isBool()&&flag.asBool();
        if((!flag.isNull()&&!flag.isBool())||(orthographic&&infinite)) {fail("invalid infinite camera frustum");return -1;}
        int index; StrBuf* out = begin(CAMERAS, &index);
        if (orthographic) {
            // glTF needs a horizontal extent; an automatic aspect exports a square frame.
            double ymag = view_height / 2, xmag = ymag * (aspect > 0 ? aspect : 1);
            strbuf_append_str(out, "{\"type\":\"orthographic\",\"orthographic\":{\"xmag\":"); number(out, xmag);
            strbuf_append_str(out, ",\"ymag\":"); number(out, ymag);
        } else {
            strbuf_append_str(out, "{\"type\":\"perspective\",\"perspective\":{\"yfov\":"); number(out, fov * M_PI / 180);
            if (aspect > 0) { strbuf_append_str(out, ",\"aspectRatio\":"); number(out, aspect); }
        }
        strbuf_append_str(out, ",\"znear\":"); number(out, near_plane);
        if(!infinite) {strbuf_append_str(out, ",\"zfar\":"); number(out, far_plane);}
        strbuf_append_str(out, "}}");
        return index;
    }
    int new_node() { nodes.append(nullptr); return (int)nodes.size() - 1; }
    // a node for e and its subtree; -1 means the element has no glTF node
    int node(ElementReader e, unsigned depth = 0, const Scene3dMatrix* parent = nullptr) {
        if(e.hasTag("lod")) {fail("distance LOD selection is not exported to glTF");return -1;}
        int topology = scene3d_drawable_kind(e.tagName());
        if (error) return -1;
        if (depth > 64) { fail("scene hierarchy exceeds depth 64"); return -1; }
        ItemReader visible = e.get_attr("visible");
        if (visible.isBool() && !visible.asBool()) return -1;
        if (topology == SCENE_SPRITE) {fail("sprite styling is not exported to glTF");return -1;}
        if (topology > SCENE_TRIANGLES) {
            const char* mode = text(e, "size-mode"); double size;
            if ((!e.get_attr("size-mode").isNull() && !mode) || (mode && strcmp(mode, "screen")) ||
                !attr_number(e, topology == SCENE_POINTS ? "size" : "width", 1, &size) || size != 1) {
                fail("point and line styling requires unit screen size"); return -1;
            }
        }
        bool branch = e.hasTag("scene") || e.hasTag("group") || e.hasTag("rigid-body") || e.hasTag("skeleton") || e.hasTag("bone") || e.hasTag("bone-group");
        if (e.hasTag("animation-clip")) { animation_clips.append(e.element()); return -1; }
        if (e.hasTag("motion-controller")) { fail("motion controllers are not exported"); return -1; }
        // glTF has no ambient light; resources, physics and colliders carry no node.
        const char* type = text(e, "type");
        if (e.hasTag("resources") || e.hasTag("geometry") || e.hasTag("material") || e.hasTag("texture") ||
            e.hasTag("physics") || e.hasTag("collider") || e.hasTag("joint") || (e.hasTag("light") && type && !strcmp(type, "ambient"))) return -1;
        bool is_mesh = topology >= SCENE_TRIANGLES, is_light = e.hasTag("light"), is_camera = e.hasTag("camera");
        if (!branch && !is_mesh && !is_light && !is_camera) { fail("unknown scene element"); return -1; }
        int index = new_node(); StrBuf* out = strbuf_new();
        const char* id = text(e, "id");
        size_t id_index=node_ids.size();
        if (id) node_ids.append({id, index, !e.get_attr("matrix").isNull(), 0});
        strbuf_append_char(out, '{');
        const char* name = text(e, "name"); if (!name) name = text(e, "id");
        if (name) { strbuf_append_str(out, "\"name\":"); string(out, name); }
        else strbuf_append_str(out, "\"name\":\"node\"");
        if (is_light && !type) { strbuf_free(out); fail("invalid light type"); return -1; }
        bool aim = is_camera || (is_light && strcmp(type, "point"));
        Scene3dMatrix local;
        if (!transform(e, out, aim, is_camera, &local)) { strbuf_free(out); return -1; }
        Scene3dMatrix world=parent?scene3d_multiply(*parent,local):local;
        node_refs.append({e.element(),index,world});
        lam::ArrayList<int> children;
        if (is_mesh) {
            GltfGeometry geometry;int mesh_index = mesh(e,topology,&geometry); if (mesh_index < 0) { strbuf_free(out); return -1; }
            unsigned morph_count=geometry.morph_count;
            const char* skeleton=text(e,"skeleton");
            if((skeleton!=nullptr)!=(geometry.joints>=0)) {strbuf_free(out);fail("skinned mesh requires both skeleton and skin attributes");return -1;}
            if(skeleton) pending_skins.append({index,skeleton,geometry,-1,world});
            if(id) node_ids[id_index].morph_count=morph_count;
            lam::ArrayList<double> weights;
            if(!stream(e,"morph-weights",weights)) {strbuf_free(out);return -1;}
            if(!e.get_attr("morph-weights").isNull() && (!morph_count || weights.size()!=morph_count)) {
                strbuf_free(out);fail("morph weights do not match geometry targets");return -1;
            }
            lam::ArrayList<double> instances; ItemReader value = e.get_attr("instances");
            // instance matrices become child nodes sharing the mesh.
            if (value.isArray() && value.asArray().length() && value.asArray().get(0).isArray()) {
                for (int64_t i = 0; i < value.asArray().length(); i++) {
                    ItemReader m = value.asArray().get(i);
                    if (!m.isArray() || m.asArray().length() != 16) { strbuf_free(out); fail("instance requires a 16-component matrix"); return -1; }
                    for (int64_t c = 0; c < 16; c++) { double n; if (!scalar(m.asArray().get(c), &n)) { strbuf_free(out); fail("invalid instance matrix"); return -1; } instances.append(n); }
                }
            } else if (!stream(e, "instances", instances)) { strbuf_free(out); return -1; }
            if (instances.size() % 16) { strbuf_free(out); fail("instances require 16-component matrices"); return -1; }
            if (instances.size() && skeleton) { strbuf_free(out); fail("instanced skinning is not exported"); return -1; }
            if (instances.size() && morph_count) { strbuf_free(out); fail("instanced morph targets are not exported"); return -1; }
            if (instances.empty()) strbuf_append_format(out, ",\"mesh\":%d", mesh_index);
            if(weights.size()) {strbuf_append_str(out,",\"weights\":");numbers(out,weights.data(),(unsigned)weights.size());}
            for (size_t i = 0; i < instances.size(); i += 16) {
                int child = new_node(); StrBuf* instance = strbuf_new();
                strbuf_append_format(instance, "{\"name\":\"instance\",\"mesh\":%d,\"matrix\":", mesh_index);
                numbers(instance, instances.data() + i, 16); strbuf_append_char(instance, '}');
                nodes[child] = instance; children.append(child);
            }
        } else if (is_light) {
            int light_index = light(e); if (light_index < 0) { strbuf_free(out); return -1; }
            strbuf_append_format(out, ",\"extensions\":{\"KHR_lights_punctual\":{\"light\":%d}}", light_index);
        } else if (is_camera) {
            int camera_index = camera(e); if (camera_index < 0) { strbuf_free(out); return -1; }
            strbuf_append_format(out, ",\"camera\":%d", camera_index);
        }
        if (branch) for (int64_t i = 0; i < e.childCount(); i++) {
            ItemReader child = e.childAt(i); if (!child.isElement()) continue;
            int c = node(child.asElement(), depth + 1, &world);
            if (error) { strbuf_free(out); return -1; }
            if (c >= 0) children.append(c);
        }
        if (children.size()) {
            strbuf_append_str(out, ",\"children\":[");
            for (size_t i = 0; i < children.size(); i++) strbuf_append_format(out, "%s%d", i ? "," : "", children[i]);
            strbuf_append_char(out, ']');
        }
        strbuf_append_char(out, '}'); nodes[index] = out; return index;
    }

    GltfNodeRef* exported_node(const void* element) {
        GltfNodeRef* result=nullptr;unsigned matches=0;
        for(auto& entry:node_refs) if(entry.element==element) {result=&entry;matches++;}
        if(matches!=1) {fail("skeleton element must occur once in the exported scene");return nullptr;}
        return result;
    }
    bool skin_bones(ElementReader parent,const Scene3dMatrix& mesh_world,lam::ArrayList<int>& joints,
            lam::ArrayList<float>& binds,unsigned depth=0) {
        if(depth>64) return fail("skeleton hierarchy exceeds depth 64");
        for(int64_t i=0;i<parent.childCount();i++) {
            ItemReader child=parent.childAt(i);
            if(!child.isElement() || (!child.asElement().hasTag("bone")&&!child.asElement().hasTag("bone-group")))
                return fail("skeleton contains an unsupported child");
            ElementReader bone=child.asElement();
            if(bone.hasTag("bone-group")) {
                if(!bone.get_attr("inverse-bind-matrix").isNull()) return fail("bone group cannot have an inverse bind matrix");
                if(!skin_bones(bone,mesh_world,joints,binds,depth+1)) return false;
                continue;
            }
            unsigned joint=(unsigned)joints.size();
            if(joint>=SCENE3D_SKIN_BONE_LIMIT) return fail("skeleton exceeds 256 bones");
            GltfNodeRef* node=exported_node(bone.element());if(!node) return false;
            double matrix[16]={1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};bool present;
            if(!vector(bone,"inverse-bind-matrix",matrix,16,&present)) return false;
            if(!present) {
                // match Radiant's inferred bind pose in the mesh's authored world frame.
                Scene3dMatrix inverse;
                if(!scene3d_inverse_affine(node->world,&inverse)) return fail("bone bind transform must be invertible");
                Scene3dMatrix inferred=scene3d_multiply(inverse,mesh_world);
                for(unsigned c=0;c<16;c++) matrix[c]=inferred.v[c];
            }
            if(matrix[3]!=0 || matrix[7]!=0 || matrix[11]!=0 || matrix[15]!=1)
                return fail("inverse bind matrix must be affine");
            float encoded[16];
            for(unsigned c=0;c<16;c++) {
                encoded[c]=(float)matrix[c];
                if(!isfinite(encoded[c])) return fail("inverse bind matrix is outside float range");
            }
            // validate the stored float32 matrix, which can lose rank during conversion.
            double determinant=(double)encoded[0]*((double)encoded[5]*encoded[10]-(double)encoded[9]*encoded[6])-
                (double)encoded[4]*((double)encoded[1]*encoded[10]-(double)encoded[9]*encoded[2])+
                (double)encoded[8]*((double)encoded[1]*encoded[6]-(double)encoded[5]*encoded[2]);
            if(!isfinite(determinant) || determinant==0) return fail("inverse bind matrix must be invertible");
            joints.append(node->index);
            for(float n:encoded) binds.append(n);
            if(!skin_bones(bone,mesh_world,joints,binds,depth+1)) return false;
        }
        return true;
    }
    // resolve rigs only after traversal: meshes may precede their skeletons.
    bool skins() {
        for(auto& pending:pending_skins) {
            const void* skeleton=nullptr;unsigned matches=0;
            for(auto& entry:definitions) if(!strcmp(entry.tag,"skeleton") && !strcmp(entry.id,pending.id))
                {skeleton=entry.element;matches++;}
            if(matches!=1) return fail("skinned mesh must name one skeleton");
            GltfNodeRef* root=exported_node(skeleton);if(!root) return false;
            lam::ArrayList<int> joints;lam::ArrayList<float> binds;
            if(!skin_bones(ElementReader((const Element*)skeleton),pending.world,joints,binds)) return false;
            if(joints.empty() || pending.geometry.max_joint>=joints.size()) return fail("skin joint index exceeds skeleton");
            // a skeleton element fixes its joint list, so equal stored binds make the whole skin equal;
            // one skin per mesh would exceed readers' skin quotas on figures built from many meshes.
            size_t bind_bytes=binds.size()*sizeof(float);
            for(auto& written:written_skins) if(written.skeleton==skeleton &&
                !memcmp(bin->str+written.bind_offset,binds.data(),bind_bytes)) {pending.skin=written.index;break;}
            if(pending.skin>=0) continue;
            int inverse=floats(binds,16,"MAT4",false,0),index;StrBuf* out=begin(SKINS,&index);
            written_skins.append({skeleton,index,bin->length-bind_bytes});
            strbuf_append_format(out,"{\"inverseBindMatrices\":%d,\"skeleton\":%d,\"joints\":[",inverse,root->index);
            for(size_t i=0;i<joints.size();i++) strbuf_append_format(out,"%s%d",i?",":"",joints[i]);
            strbuf_append_str(out,"]}");pending.skin=index;
        }
        return true;
    }

    // tracks resolve after traversal because a clip can precede its target node.
    bool animations() {
        static const struct { const char* scene; const char* gltf; const char* kind; unsigned width; } paths[] = {
            {"position", "translation", "vector", 3}, {"quaternion", "rotation", "quaternion", 4},
            {"scale", "scale", "vector", 3}
        };
        for (const void* value : animation_clips) {
            ElementReader clip((const Element*)value); StrBuf* samplers=strbuf_new(); StrBuf* channels=strbuf_new();
            double duration; if(!attr_number(clip,"duration",-1,&duration) || !isfinite((float)duration)) {
                strbuf_free(samplers);strbuf_free(channels);return fail("animation duration is outside float range");
            }
            lam::ArrayList<GltfAnimationTarget> targets;
            unsigned tracks=0;
            for (int64_t i=0;i<clip.childCount()&&!error;i++) {
                ItemReader child=clip.childAt(i);
                if (!child.isElement() || !child.asElement().hasTag("keyframe-track")) { fail("animation clip contains an unsupported child"); break; }
                ElementReader track=child.asElement(); const char* path=text(track,"path"); const char* dot=path?strrchr(path,'.'):nullptr;
                if (!dot || dot==path) { fail("animation track requires a node property path"); break; }
                int node_index=-1; unsigned matches=0,morph_count=0; bool matrix=false;
                for (auto& node_id:node_ids) if (strlen(node_id.id)==(size_t)(dot-path) && !memcmp(node_id.id,path,dot-path)) {
                    node_index=node_id.index;matrix=node_id.matrix;morph_count=node_id.morph_count;matches++;
                }
                if (matches!=1) { fail("animation track target must name one exported node"); break; }
                if (matrix) { fail("TRS animation cannot target a matrix node"); break; }
                const char* kind=text(track,"type"); const char* interpolation=text(track,"interpolation");
                if (!interpolation) interpolation="linear";
                const char* gltf_interpolation=!strcmp(interpolation,"linear")?"LINEAR":!strcmp(interpolation,"discrete")?"STEP":!strcmp(interpolation,"hermite")?"CUBICSPLINE":nullptr;
                const char* property=nullptr;unsigned width=0;
                for (auto& spec:paths) if (!strcmp(dot+1,spec.scene) && kind && !strcmp(kind,spec.kind)) {property=spec.gltf;width=spec.width;break;}
                if(!strcmp(dot+1,"morph-weights") && kind && !strcmp(kind,"vector") && morph_count) {property="weights";width=morph_count;}
                if (!property || !gltf_interpolation) { fail("animation track property or interpolation is not exported"); break; }
                for (auto& target:targets) if (target.node==node_index && !strcmp(target.property,property))
                    { fail("animation clip has duplicate node property targets"); break; }
                if(error) break;
                targets.append({node_index,property});
                lam::ArrayList<double> times,values,in,out;
                bool cubic=!strcmp(interpolation,"hermite");
                if (!stream(track,"times",times)||!stream(track,"values",values)||
                    (cubic&&(!stream(track,"in-tangents",in)||!stream(track,"out-tangents",out)))) break;
                if (times.empty() || values.size()!=times.size()*width || (cubic&&(in.size()!=values.size()||out.size()!=values.size()))) {
                    fail("invalid animation track component counts");break;
                }
                lam::ArrayList<float> time_values,output_values;
                for (size_t k=0;k<times.size();k++) {
                    if (times[k]<0 || (k&&(float)times[k]<=(float)times[k-1]) || !isfinite((float)times[k])) { fail("animation times must be finite and strictly increasing as float32");break; }
                    if (!strcmp(property,"rotation")) {
                        double norm=0;for(unsigned c=0;c<4;c++) norm+=values[k*4+c]*values[k*4+c];
                        if (!isfinite(norm) || fabs(norm-1.0)>0.0001) { fail("animation quaternion must be normalized");break; }
                    }
                    time_values.append((float)times[k]);
                    for (unsigned part=0;part<(cubic?3u:1u);part++) for (unsigned c=0;c<width;c++) {
                        double n=cubic?(part==0?in[k*width+c]:part==1?values[k*width+c]:out[k*width+c]):values[k*width+c];
                        if (!isfinite((float)n)) { fail("animation value is outside float range");break; }
                        output_values.append((float)n);
                    }
                }
                if(error) break;
                float end=(float)duration,last=time_values.back();
                if(duration>=0 && end<last) {fail("animation duration ends before a track");break;}
                if(duration>=0 && end>last) {
                    // glTF derives clip duration from keys; append a constant tail without changing the preceding curve.
                    if(cubic) for(unsigned c=0;c<width;c++) output_values[output_values.size()-width+c]=0;
                    time_values.append(end);
                    for(unsigned part=0;part<(cubic?3u:1u);part++) for(unsigned c=0;c<width;c++)
                        output_values.append(cubic&&part!=1?0:(float)values[(times.size()-1)*width+c]);
                }
                int input=floats(time_values,1,"SCALAR",true,0);
                bool weights=!strcmp(property,"weights");
                int output=floats(output_values,weights?1:width,weights?"SCALAR":width==4?"VEC4":"VEC3",false,0);
                strbuf_append_format(samplers,"%s{\"input\":%d,\"output\":%d,\"interpolation\":\"%s\"}",tracks?",":"",input,output,gltf_interpolation);
                strbuf_append_format(channels,"%s{\"sampler\":%u,\"target\":{\"node\":%d,\"path\":\"%s\"}}",tracks?",":"",tracks,node_index,property);
                tracks++;
            }
            if (!error && !tracks) fail("animation clip has no exportable tracks");
            if (!error) {
                int index;StrBuf* animation=begin(ANIMATIONS,&index);strbuf_append_char(animation,'{');
                const char* label=text(clip,"label");if(!label) label=text(clip,"id");
                if(label) {strbuf_append_str(animation,"\"name\":");string(animation,label);strbuf_append_char(animation,',');}
                strbuf_append_format(animation,"\"samplers\":[%s],\"channels\":[%s]}",samplers->str,channels->str);
            }
            strbuf_free(samplers);strbuf_free(channels);
            if(error) return false;
        }
        return true;
    }

    // ---- document ----

    bool document(Item root_item, bool binary, StrBuf* result) {
        binary_output = binary;
        ItemReader root(root_item.to_const());
        if (!root.isElement()) return fail("glTF export expects a scene element tree");
        ElementReader scene = root.asElement(); collect(scene);
        lam::ArrayList<int> roots;
        // retain a scene node when its identity or transform affects the exported graph.
        bool scene_node=!scene.get_attr("id").isNull() || !scene.get_attr("matrix").isNull() ||
            !scene.get_attr("position").isNull() || !scene.get_attr("rotation").isNull() ||
            !scene.get_attr("quaternion").isNull() || !scene.get_attr("scale").isNull();
        if (scene.hasTag("scene") && !scene_node) {
            for (int64_t i = 0; i < scene.childCount(); i++) {
                ItemReader child = scene.childAt(i); if (!child.isElement()) continue;
                int n = node(child.asElement()); if (n >= 0) roots.append(n);
            }
        } else { int n = node(scene); if (n >= 0) roots.append(n); }
        if (error || !skins() || !animations()) return false;
        StrBuf* json = strbuf_new();
        strbuf_append_str(json, "{\"asset\":{\"version\":\"2.0\",\"generator\":\"Lambda\"}");
        const char* used[4+SCENE_EXTENSION_COUNT]; unsigned used_count = 0;
        for(unsigned i=0;i<SCENE_EXTENSION_COUNT;i++) if(physical_extensions[i]) used[used_count++]=scene3d_extension_specs[i].name;
        if (texture_transform) used[used_count++] = "KHR_texture_transform";
        if (unlit) used[used_count++] = "KHR_materials_unlit";
        if (emissive_strength) used[used_count++] = "KHR_materials_emissive_strength";
        if (lights_used) used[used_count++] = "KHR_lights_punctual";
        if (used_count) {
            strbuf_append_str(json, ",\"extensionsUsed\":[");
            for (unsigned i = 0; i < used_count; i++) strbuf_append_format(json, "%s\"%s\"", i ? "," : "", used[i]);
            strbuf_append_char(json, ']');
        }
        strbuf_append_str(json, ",\"scene\":0,\"scenes\":[{\"nodes\":[");
        for (size_t i = 0; i < roots.size(); i++) strbuf_append_format(json, "%s%d", i ? "," : "", roots[i]);
        strbuf_append_str(json, "]}]");
        if (nodes.size()) {
            strbuf_append_str(json, ",\"nodes\":[");
            for (size_t i = 0; i < nodes.size(); i++) {
                if (i) strbuf_append_char(json, ',');
                strbuf_append_str_n(json,nodes[i]->str,nodes[i]->length-1);
                for(auto& skin:pending_skins) if(skin.node==(int)i) strbuf_append_format(json,",\"skin\":%d",skin.skin);
                strbuf_append_char(json,'}');
            }
            strbuf_append_char(json, ']');
        }
        for (unsigned p = 0; p < PART_COUNT; p++) if (counts[p] && p != LIGHTS)
            strbuf_append_format(json, ",\"%s\":[%s]", PART_NAMES[p], parts[p]->str);
        if (counts[LIGHTS]) strbuf_append_format(json, ",\"extensions\":{\"KHR_lights_punctual\":{\"lights\":[%s]}}", parts[LIGHTS]->str);
        while (bin->length % 4) strbuf_append_char(bin, 0);
        if (bin->length) {
            strbuf_append_format(json, ",\"buffers\":[{\"byteLength\":%zu", bin->length);
            if (!binary) {
                char* encoded = base64_encode_alloc((const uint8_t*)bin->str, bin->length, BASE64_STD);
                if (!encoded) { strbuf_free(json); return fail("buffer encoding allocation failed"); }
                strbuf_append_str(json, ",\"uri\":\"data:application/octet-stream;base64,"); strbuf_append_str(json, encoded);
                strbuf_append_char(json, '"'); mem_free(encoded);
            }
            strbuf_append_str(json, "}]");
        }
        strbuf_append_char(json, '}');
        if (!binary) { strbuf_append_str_n(result, json->str, json->length); strbuf_free(json); return true; }
        // GLB 2.0: header, space-padded JSON chunk, zero-padded BIN chunk.
        while (json->length % 4) strbuf_append_char(json, ' ');
        size_t total = 12 + 8 + json->length + (bin->length ? 8 + bin->length : 0);
        if (total > 0xffffffffu) { strbuf_free(json); return fail("GLB exceeds 4 GiB"); }
        strbuf_append_str_n(result, "glTF", 4); glb_write_word(result, 2); glb_write_word(result, (uint32_t)total);
        glb_write_word(result, (uint32_t)json->length); glb_write_word(result, 0x4e4f534a); strbuf_append_str_n(result, json->str, json->length);
        if (bin->length) { glb_write_word(result, (uint32_t)bin->length); glb_write_word(result, 0x004e4942); strbuf_append_str_n(result, bin->str, bin->length); }
        strbuf_free(json); return true;
    }
};
}

bool format_gltf_bytes(Item root, bool binary, StrBuf* out, const char** error) {
    ItemReader value(root.to_const());
    if (binary && value.isElement() && value.asElement().hasTag("glb-document"))
        return glb_write_document(value.asElement(), out, error);
    GltfExport exporter;
    bool ok = exporter.document(root, binary, out);
    if (!ok) log_error("glTF export: %s", exporter.error ? exporter.error : "failed");
    if (error) *error = ok ? nullptr : exporter.error ? exporter.error : "failed";
    return ok;
}

String* format_gltf(Pool* pool, Item root) {
    StrBuf* out = strbuf_new(); String* result = nullptr;
    if (format_gltf_bytes(root, false, out, nullptr)) result = string_from_strview(strview_init(out->str, out->length), pool);
    strbuf_free(out); return result;
}
