/**
 * Lambda Unified Font Module — @font-face Descriptor Registry
 *
 * Manages registered @font-face descriptors:
 *   register, find (best-match), list, load, clear.
 *
 * CSS @font-face rule parsing stays in Radiant; this module only
 * stores and queries the descriptors.
 *
 * Copyright (c) 2025 Lambda Script Project
 */

#include "font_internal.h"
#include "font_tables.h"
#include "../str.h"
#include "../generation.h"
#include "../hashmap_helpers.h"
#include "../memtrack.h"

typedef struct FontRegisteredFamily {
    const char* name;
} FontRegisteredFamily;
HASHMAP_DEFINE_ICSTRKEY(font_registered_family, FontRegisteredFamily, name)

// ============================================================================
// Register
// ============================================================================

static bool font_face_equal_string(const char* a, const char* b) {
    return a == b || (a && b && strcmp(a, b) == 0);
}

static bool font_face_same_resource(const FontFaceEntry* entry, const FontFaceDesc* desc) {
    if (entry->definition != desc->definition || entry->weight != desc->weight ||
        entry->slant != desc->slant ||
        entry->has_pending_sources != desc->has_pending_sources ||
        entry->source_count != desc->source_count ||
        entry->unicode_range_count != desc->unicode_range_count) return false;
    for (int i = 0; i < entry->source_count; i++) {
        const FontFaceSource* a = &entry->sources[i];
        const FontFaceSource* b = &desc->sources[i];
        if (!font_face_equal_string(a->path, b->path) ||
            !font_face_equal_string(a->format, b->format) ||
            !font_face_equal_string(a->local_name, b->local_name) ||
            a->data_length != b->data_length ||
            (a->data_length && (!b->data || memcmp(a->data, b->data, a->data_length) != 0))) return false;
    }
    for (int i = 0; i < entry->unicode_range_count; i++) {
        if (entry->unicode_ranges[i].start_codepoint != desc->unicode_ranges[i].start_codepoint ||
            entry->unicode_ranges[i].end_codepoint != desc->unicode_ranges[i].end_codepoint) return false;
    }
    return true;
}

bool font_face_register(FontContext* ctx, const FontFaceDesc* desc) {
    if (!ctx || !desc || !desc->family) return false;
    if ((desc->source_count && !desc->sources) ||
        (desc->unicode_range_count && !desc->unicode_ranges)) return false;

    int last_family = -1;
    for (int i = ctx->face_descriptor_count - 1; i >= 0; i--) {
        FontFaceEntry* entry = ctx->face_descriptors[i];
        if (str_icmp_cstr(entry->family, desc->family) != 0) continue;
        if (last_family < 0) last_family = i;
        if (!font_face_same_resource(entry, desc)) continue;
        entry->explicitly_loaded |= desc->explicitly_loaded;

        // generated math repeatedly references the same font URLs. Reuse the
        // resource and its loaded handle while preserving last-rule precedence.
        if (i != last_family) {
            memmove(&ctx->face_descriptors[i], &ctx->face_descriptors[i + 1],
                (size_t)(last_family - i) * sizeof(FontFaceEntry*));
            ctx->face_descriptors[last_family] = entry;
            ctx->resource_generation = generation_next(ctx->resource_generation);
        }
        return true;
    }

    // grow the array if needed
    if (ctx->face_descriptor_count >= ctx->face_descriptor_capacity) {
        int new_cap = (ctx->face_descriptor_capacity == 0) ? 8
                          : ctx->face_descriptor_capacity * 2;
        FontFaceEntry** new_arr = (FontFaceEntry**)pool_calloc(
            ctx->pool, (size_t)new_cap * sizeof(FontFaceEntry*));
        if (!new_arr) return false;

        if (ctx->face_descriptors && ctx->face_descriptor_count > 0) {
            memcpy(new_arr, ctx->face_descriptors,
                   (size_t)ctx->face_descriptor_count * sizeof(FontFaceEntry*));
        }
        // old array is pool-allocated, will be freed with pool
        ctx->face_descriptors = new_arr;
        ctx->face_descriptor_capacity = new_cap;
    }

    // allocate entry
    FontFaceEntry* entry = (FontFaceEntry*)pool_calloc(ctx->pool, sizeof(FontFaceEntry));
    if (!entry) return false;

    // copy family name
    entry->family = arena_strdup(ctx->arena, desc->family);
    entry->weight = desc->weight;
    entry->slant  = desc->slant;
    entry->loaded_handle = NULL;
    entry->has_pending_sources = desc->has_pending_sources;
    entry->load_state = FONT_FACE_UNLOADED;
    entry->definition = desc->definition;
    entry->explicitly_loaded = desc->explicitly_loaded;

    // copy sources
    if (desc->source_count > 0 && desc->sources) {
        entry->sources = (FontFaceSource*)pool_calloc(
            ctx->pool, (size_t)desc->source_count * sizeof(FontFaceSource));
        if (!entry->sources) return false;

        entry->source_count = desc->source_count;
        for (int i = 0; i < desc->source_count; i++) {
            if (desc->sources[i].local_name) {
                entry->sources[i].local_name = arena_strdup(ctx->arena, desc->sources[i].local_name);
            }
            if (desc->sources[i].path) {
                entry->sources[i].path = arena_strdup(ctx->arena, desc->sources[i].path);
            }
            if (desc->sources[i].format) {
                entry->sources[i].format = arena_strdup(ctx->arena, desc->sources[i].format);
            }
            if (desc->sources[i].data && desc->sources[i].data_length) {
                // retain the snapshot independently of the caller's binary/GC lifetime.
                size_t length = desc->sources[i].data_length;
                uint8_t* data = (uint8_t*)arena_alloc(ctx->arena, length);
                if (!data) return false;
                memcpy(data, desc->sources[i].data, length);
                entry->sources[i].data = data;
                entry->sources[i].data_length = length;
            }
        }
    }

    if (desc->unicode_range_count > 0 && desc->unicode_ranges) {
        entry->unicode_ranges = (FontFaceUnicodeRange*)pool_calloc(
            ctx->pool, (size_t)desc->unicode_range_count * sizeof(FontFaceUnicodeRange));
        if (!entry->unicode_ranges) return false;
        memcpy(entry->unicode_ranges, desc->unicode_ranges,
               (size_t)desc->unicode_range_count * sizeof(FontFaceUnicodeRange));
        entry->unicode_range_count = desc->unicode_range_count;
    }

    // resolution asks about membership even on cache hits. Avoid rescanning every
    // @font-face rule retained by a long-lived document for each text run.
    if (!ctx->face_descriptor_count) ctx->face_families = font_registered_family_new(0);
    if (ctx->face_families) {
        FontRegisteredFamily family = {entry->family};
        hashmap_set(ctx->face_families, &family);
        if (hashmap_oom(ctx->face_families)) {
            // a partial index cannot answer a negative lookup.
            hashmap_free(ctx->face_families);
            ctx->face_families = NULL;
        }
    }
    ctx->face_descriptors[ctx->face_descriptor_count++] = entry;
    ctx->resource_generation = generation_next(ctx->resource_generation);

    // retain distinct resources: unicode-range and source order select a face per glyph.
    log_info("font_face: registered '%s' (weight=%d, slant=%d, sources=%d, ranges=%d)",
             desc->family, (int)desc->weight, (int)desc->slant, desc->source_count,
             desc->unicode_range_count);
    return true;
}

bool font_face_definition_is_loaded(const FontContext* ctx, uint64_t definition) {
    if (!ctx || !definition) return false;
    // The face can have separate entries for its original and downloaded sources.
    for (int i = ctx->face_descriptor_count - 1; i >= 0; i--) {
        FontFaceEntry* entry = ctx->face_descriptors[i];
        if (entry->definition == definition && (entry->loaded_handle || entry->explicitly_loaded))
            return true;
    }
    return false;
}

int font_face_slant_distance(FontSlant a, FontSlant b) {
    if (a == b) return 0;
    return 100; // penalty for slant mismatch
}

static bool font_face_range_includes(const FontFaceEntry* entry, uint32_t codepoint) {
    if (!entry || entry->unicode_range_count == 0 || !entry->unicode_ranges) return true;
    for (int i = 0; i < entry->unicode_range_count; i++) {
        FontFaceUnicodeRange range = entry->unicode_ranges[i];
        if (codepoint >= range.start_codepoint && codepoint <= range.end_codepoint) return true;
    }
    return false;
}

static FontWeight font_face_matching_weight(FontWeight weight) {
    // CSS Fonts 4: auto matches as normal but does not clamp the requested variation axis.
    return weight == FONT_WEIGHT_AUTO ? FONT_WEIGHT_NORMAL : weight;
}

static const FontFaceEntry* font_face_find_matching(FontContext* ctx, const char* family,
                                                     FontWeight weight, FontSlant slant,
                                                     bool filter_codepoint, uint32_t codepoint) {
    if (!ctx || !family) return NULL;
    weight = font_face_matching_weight(weight);

    const FontFaceEntry* best = NULL;
    int best_slant_distance = INT32_MAX;
    // CSS resolves overlapping matching @font-face rules in reverse definition order.
    for (int i = ctx->face_descriptor_count - 1; i >= 0; i--) {
        FontFaceEntry* entry = ctx->face_descriptors[i];
        if (!entry || !entry->family) continue;
        if (str_icmp_cstr(entry->family, family) != 0) continue;
        if (filter_codepoint && !font_face_range_includes(entry, codepoint)) continue;

        int entry_slant_distance = font_face_slant_distance(entry->slant, slant);
        if (!best || entry_slant_distance < best_slant_distance ||
            (entry_slant_distance == best_slant_distance &&
             font_css_weight_is_better((int)weight, (int)font_face_matching_weight(entry->weight),
                                       (int)font_face_matching_weight(best->weight)))) {
            best_slant_distance = entry_slant_distance;
            best = entry;
        }
    }
    return best;
}

// ============================================================================
// Find best-matching registered descriptor
// ============================================================================

const FontFaceEntry* font_face_find_internal(FontContext* ctx, const char* family,
                                              FontWeight weight, FontSlant slant) {
    // A FontProp needs one face before individual glyphs are known; use basic
    // Latin for its default metrics and select the exact range per glyph later.
    const FontFaceEntry* latin = font_face_find_matching(
        ctx, family, weight, slant, true, (uint32_t)'a');
    return latin ? latin : font_face_find_matching(ctx, family, weight, slant, false, 0);
}

bool font_face_family_registered(FontContext* ctx, const char* family) {
    if (!ctx || !family) return false;
    if (ctx->face_families) {
        FontRegisteredFamily key = {family};
        return hashmap_get(ctx->face_families, &key) != NULL;
    }

    for (int i = 0; i < ctx->face_descriptor_count; i++) {
        FontFaceEntry* entry = ctx->face_descriptors[i];
        if (!entry || !entry->family) continue;
        if (str_icmp_cstr(entry->family, family) == 0) {
            return true;
        }
    }
    return false;
}

// ============================================================================
// Public: find (returns FontFaceDesc view of internal entry)
// ============================================================================

// we return a pointer into a static FontFaceDesc that mirrors the internal entry;
// the caller should not modify or free it.  It's valid until the next call
// to font_face_find.

const FontFaceDesc* font_face_find(FontContext* ctx, const FontStyleDesc* style) {
    if (!ctx || !style) return NULL;

    const FontFaceEntry* entry = font_face_find_internal(
        ctx, style->family, style->weight, style->slant);
    if (!entry) return NULL;

    // build a public-facing FontFaceDesc that aliases the internal data
    // (thread-local static for simplicity; Radiant is single-threaded)
    static FontFaceDesc desc;
    static FontFaceSource srcs[16]; // max 16 sources

    desc.family = entry->family;
    desc.weight = entry->weight;
    desc.slant  = entry->slant;
    desc.unicode_ranges = entry->unicode_ranges;
    desc.unicode_range_count = entry->unicode_range_count;
    desc.has_pending_sources = entry->has_pending_sources;
    desc.definition = entry->definition;
    desc.explicitly_loaded = entry->explicitly_loaded;

    int n = entry->source_count;
    if (n > 16) n = 16;
    for (int i = 0; i < n; i++) {
        srcs[i] = entry->sources[i];
    }
    desc.sources = srcs;
    desc.source_count = n;

    return &desc;
}

// ============================================================================
// List all descriptors for a family
// ============================================================================

int font_face_list(FontContext* ctx, const char* family,
                   const FontFaceDesc** out, int max_out) {
    if (!ctx || !family || !out || max_out <= 0) return 0;

    // reuse a small static array for returning public-facing descriptors
    static FontFaceDesc descs[64];
    static FontFaceSource srcs_pool[64][16];
    int count = 0;

    for (int i = 0; i < ctx->face_descriptor_count && count < max_out && count < 64; i++) {
        FontFaceEntry* entry = ctx->face_descriptors[i];
        if (!entry || !entry->family) continue;
        if (str_icmp_cstr(entry->family, family) != 0) continue;

        FontFaceDesc* d = &descs[count];
        d->family = entry->family;
        d->weight = entry->weight;
        d->slant  = entry->slant;
        d->unicode_ranges = entry->unicode_ranges;
        d->unicode_range_count = entry->unicode_range_count;
        d->has_pending_sources = entry->has_pending_sources;
        d->definition = entry->definition;
        d->explicitly_loaded = entry->explicitly_loaded;

        int n = entry->source_count;
        if (n > 16) n = 16;
        for (int j = 0; j < n; j++) {
            srcs_pool[count][j] = entry->sources[j];
        }
        d->sources = srcs_pool[count];
        d->source_count = n;

        out[count] = d;
        count++;
    }

    return count;
}

// ============================================================================
// Load a font from a registered descriptor (tries sources in order)
// ============================================================================

static FontHandle* font_face_load_local(FontContext* ctx, const char* name,
        const FontStyleDesc* style, float physical_size) {
    FontEntry* local = font_database_get_by_postscript_name_internal(ctx->database, name);
    int face_index = local && local->is_collection ? local->collection_index : 0;
    char* owned_path = local ? NULL : font_platform_find_fallback(name, &face_index);
    const char* path = local ? local->file_path : owned_path;
    if (!path) {
        local = font_database_find_local_name_internal(ctx->database, name);
        if (local) {
            path = local->file_path;
            face_index = local->is_collection ? local->collection_index : 0;
        }
    }
    FontHandle* handle = path ? font_load_face_internal(ctx, path, face_index,
        style->size_px, physical_size, style->weight, style->slant) : NULL;
    if (owned_path) mem_free(owned_path);
    if (!handle) return NULL;
    NameTable* names = font_tables_get_name(handle->tables);
    // platform font lookup can substitute families; local() accepts only the
    // font's own unique full/PostScript name, then tries the next source.
    if (!names || ((!names->full_name || str_icmp_cstr(names->full_name, name)) &&
            (!names->postscript_name || str_icmp_cstr(names->postscript_name, name)))) {
        font_handle_release(handle);
        return NULL;
    }
    return handle;
}

FontHandle* font_face_load_source(FontContext* ctx, const FontFaceSource* source,
                                  const FontStyleDesc* style) {
    if (!ctx || !source || !style) return NULL;
    float physical_size = style->size_px * ctx->config.pixel_ratio;
    const char* path = source->path;
    FontHandle* handle = NULL;
    if (source->local_name) {
        handle = font_face_load_local(ctx, source->local_name, style, physical_size);
    } else if (source->data) {
        handle = font_load_from_memory(ctx, source->data, source->data_length, style);
    } else if (path && strncmp(path, "data:", 5) == 0) {
        handle = font_load_from_data_uri(ctx, path, style);
    } else if (path) {
        handle = font_load_face_internal(ctx, path, 0, style->size_px, physical_size,
                                         style->weight, style->slant);
    }
    // A platform font handle without readable tables cannot supply glyphs.
    if (handle && !handle->tables) {
        font_handle_release(handle);
        return NULL;
    }
    if (handle) handle->is_document_font = true;
    return handle;
}

static FontHandle* font_face_load_entry(FontContext* ctx, const FontFaceEntry* entry,
                                        float size_px, FontWeight requested_weight) {
    if (!ctx || !entry) return NULL;
    if (entry->load_state != FONT_FACE_UNLOADED) return NULL;

    float pixel_ratio = ctx->config.pixel_ratio;
    float physical_size = size_px * pixel_ratio;
    FontStyleDesc style = {
        .family = entry->family, .size_px = size_px,
        .weight = entry->weight == FONT_WEIGHT_AUTO
            ? font_face_matching_weight(requested_weight) : entry->weight,
        .slant = entry->slant,
    };

    // the retained instance includes the effective weight, not just its size.
    if (entry && entry->loaded_handle &&
        entry->loaded_handle->size_px == size_px &&
        entry->loaded_handle->physical_size_px == physical_size &&
        entry->loaded_handle->weight == style.weight) {
        font_handle_retain(entry->loaded_handle);
        return entry->loaded_handle;
    }

    // A src list is a format fallback list, not a glyph-coverage preference list.
    for (int i = 0; i < entry->source_count; i++) {
        const char* src_path = entry->sources[i].path;
        const FontFaceSource* source = &entry->sources[i];
        if (!src_path && !source->data && !source->local_name) continue;

        FontHandle* handle = font_face_load_source(ctx, source, &style);
        if (handle) {
            // cache in entry for future loads (mutable cast is safe here)
            if (entry) {
                FontFaceEntry* mutable_entry = (FontFaceEntry*)entry;
                if (!mutable_entry->loaded_handle) ctx->resource_generation = generation_next(ctx->resource_generation);
                // loaded_handle caches only one size; replacing it must drop the
                // previous retained size-specific handle or document fonts leak.
                if (mutable_entry->loaded_handle && mutable_entry->loaded_handle != handle) {
                    font_handle_release(mutable_entry->loaded_handle);
                }
                mutable_entry->loaded_handle = handle;
                font_handle_retain(handle); // entry holds a ref too
            }
            log_info("font_face: loaded '%s' from source %d: %s",
                     entry->family, i, source->local_name ? source->local_name :
                     (src_path ? src_path : "memory snapshot"));
            return handle;
        }

        log_debug("font_face: source %d failed for '%s': %s", i, entry->family,
                  src_path ? src_path : "memory snapshot");
    }

    // the current list is immutable; a download publishes a new entry and
    // generation, so pending faces use fallback without retrying local misses.
    ((FontFaceEntry*)entry)->load_state = entry->has_pending_sources
        ? FONT_FACE_PENDING : FONT_FACE_FAILED;
    ctx->resource_generation = generation_next(ctx->resource_generation);
    if (entry->has_pending_sources) {
        log_debug("font_face: waiting for downloaded sources for '%s'", entry->family);
        return NULL;
    }
    log_error("font_face: all sources failed for '%s'", entry->family);
    return NULL;
}

FontHandle* font_face_load(FontContext* ctx, const FontFaceDesc* desc,
                            float size_px) {
    if (!ctx || !desc) return NULL;
    const FontFaceEntry* entry = font_face_find_internal(
        ctx, desc->family, desc->weight, desc->slant);
    return font_face_load_entry(ctx, entry, size_px, desc->weight);
}

static FontHandle* font_face_load_for_codepoint(FontContext* ctx,
                                                const FontStyleDesc* style,
                                                uint32_t codepoint) {
    if (!ctx || !style) return NULL;
    const FontFaceEntry* entry = font_face_find_matching(
        ctx, style->family, style->weight, style->slant, true, codepoint);
    return font_face_load_entry(ctx, entry, style->size_px, style->weight);
}

FontHandle* font_resolve_document_face_for_codepoint(FontContext* ctx,
                                                      const FontStyleDesc* style,
                                                      uint32_t codepoint) {
    if (!ctx || !style || !style->family) return NULL;

    const char* cursor = style->family;
    char family[256];
    while (font_family_list_next(&cursor, family, sizeof(family))) {
        if (!font_face_family_registered(ctx, family)) continue;
        FontStyleDesc candidate = *style;
        candidate.family = family;
        FontHandle* handle = font_face_load_for_codepoint(ctx, &candidate, codepoint);
        if (handle && font_has_codepoint(handle, codepoint)) return handle;
        if (handle) font_handle_release(handle);
    }
    return NULL;
}

// ============================================================================
// Clear all registered descriptors
// ============================================================================

void font_face_clear(FontContext* ctx) {
    if (!ctx) return;
    if (ctx->face_families) {
        hashmap_free(ctx->face_families);
        ctx->face_families = NULL;
    }
    if (ctx->face_descriptor_count) ctx->resource_generation = generation_next(ctx->resource_generation);

    for (int i = 0; i < ctx->face_descriptor_count; i++) {
        FontFaceEntry* entry = ctx->face_descriptors[i];
        if (!entry) continue;

        // release loaded handle if any
        if (entry->loaded_handle) {
            font_handle_release(entry->loaded_handle);
            entry->loaded_handle = NULL;
        }
        // entry/strings are pool/arena-allocated, freed on destroy
    }

    ctx->face_descriptor_count = 0;
    log_info("font_face: cleared all descriptors");
}
