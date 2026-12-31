// #define _POSIX_C_SOURCE 200809L
#include "dom_element.hpp"
#include "dom_svg_context.h"

#include "dom_lifecycle.hpp"
#include "style_epoch.hpp"
#include "css_formatter.hpp"
#include "css_style_node.hpp"
#include "css_parser.hpp"
#include "selector_matcher.hpp"
#include "css_counter_hook.h"
#include "lib/hashmap.h"
#include "lib/mem_factory.h"
#include "lib/hashmap_typed.hpp"
#include "lib/arraylist.hpp"
#include "lib/strbuf.h"
#include "lib/stringbuf.h"
#include "lib/string.h"
#include "lib/log.h"
#include "lib/strview.h"
#include "lib/str.h"
#include "lib/language_preferences.h"
#include "lib/url.h"
#include "lib/utf.h"
#include "lib/arena.h"
#include "lib/memtrack.h"
#include "lib/mem_grow.hpp"
#include "lib/math_checked.hpp"
#include "../../core/data.hpp"  // For get_type_id, and proper type definitions
#include "../../core/well_known_markup_names.h"
#include "../../core/mark_reader.hpp"  // For ElementReader
#include "../../format/format.h"
#include "../../io/mark_editor.hpp"  // For MarkEditor
#include "../../io/mark_builder.hpp" // For MarkBuilder
#include "../input.hpp"
#include "../input-parsers.h"
#include "../html5/html5_parser.h"
#include <limits.h>

extern "C" uint32_t dom_mutation_epoch(DomDocument* doc) {
    return doc ? doc->mutation_epoch : 0;
}

DomElement* dom_create_backed_element_identity(DomDocument* document,
        const char* tag, const char* namespace_uri, bool qualified) {
    if (!document || !document->input || !tag || !tag[0]) return nullptr;
    bool html = !document->xml_document;
    char* normalized = nullptr;
    if (!qualified && html) {
        size_t length = strlen(tag);
        normalized = (char*)mem_alloc(length + 1, MEM_CAT_DOM);
        if (!normalized) return nullptr;
        for (size_t i = 0; i <= length; i++)
            normalized[i] = tag[i] >= 'A' && tag[i] <= 'Z' ? tag[i] + ('a' - 'A') : tag[i];
        tag = normalized;
    }
    const char* uri = qualified ? (namespace_uri ? namespace_uri : "")
        : html ? "http://www.w3.org/1999/xhtml" : "";
    const char* colon = qualified ? strchr(tag, ':') : nullptr;
    const char* local = colon ? colon + 1 : tag;
    MarkBuilder builder(document->input);
    Item backing = builder.element(tag).final();
    DomElement* element = backing.element ? dom_element_create(document, tag, backing.element) : nullptr;
    if (element && !dom_element_set_namespace_identity(element, uri, local)) element = nullptr;
    if (normalized) mem_free(normalized);
    return element;
}

static const int MAX_DOM_BUILD_DEPTH = 512;

bool dom_backing_item_matches(Item item, DomNode* child) {
    TypeId type = get_type_id(item);
    if (child->is_element())
        return type == LMD_TYPE_ELEMENT && item.element == dom_element_to_element(child->as_element());
    if (child->is_comment())
        return child->as_comment()->native_element && type == LMD_TYPE_ELEMENT &&
            item.element == child->as_comment()->native_element;
    if (child->is_text())
        return child->as_text()->native_string && type == LMD_TYPE_STRING &&
            item.get_string() == child->as_text()->native_string;
    return false;
}

int64_t dom_backed_node_index(DomElement* parent, DomNode* child) {
    if (!parent || !child) return -1;
    if (child->is_element() && (!parent->doc || !parent->doc->input)) return -1;
    Element* parent_backing = dom_element_to_element(parent);
    if (!parent_backing || parent_backing->length < 0 ||
            (parent_backing->length && !parent_backing->items)) return -1;
    for (int64_t i = 0; i < parent_backing->length; i++) {
        if (dom_backing_item_matches(parent_backing->items[i], child)) return i;
    }
    return -1;
}

static int dom_find_nested_backing(Array* array, DomNode* child, int depth,
                                   Array** owner, int64_t* index) {
    if (!array || depth > MAX_DOM_BUILD_DEPTH || array->length < 0 || array->is_ndim || array->is_view ||
            container_js_elements_kind(array) == JS_ELEMENTS_SPARSE_TAGGED ||
            (array->length && !array->items)) return -1;
    for (int64_t i = 0; i < array->length; i++) {
        Item item = array_item_read(array, i);
        if (dom_backing_item_matches(item, child)) { *owner = array; *index = i; return 1; }
        if (get_type_id(item) == LMD_TYPE_ARRAY) {
            int found = dom_find_nested_backing(item.array, child, depth + 1, owner, index);
            if (found) return found;
        }
    }
    return 0;
}

static int dom_find_nested_backing_in_parent(DomElement* parent, DomNode* child,
                                            Array** owner, int64_t* index,
                                            int64_t* top_index = nullptr) {
    if (!parent->doc || !parent->doc->input || parent->is_synthetic()) return 0;
    Element* backing = dom_element_to_element(parent);
    if (backing->length < 0 || (backing->length && !backing->items)) return -1;
    for (int64_t i = 0; i < backing->length; i++) {
        Item item = backing->items[i];
        if (get_type_id(item) != LMD_TYPE_ARRAY) continue;
        int found = dom_find_nested_backing(item.array, child, 0, owner, index);
        if (found > 0 && top_index) *top_index = i;
        if (found) return found;
    }
    return 0;
}

static bool dom_nested_array_owned(DomElement* parent, Array* owner) {
    Pool* pool = parent->doc->input->pool;
    return (dom_document_owns_node_storage(parent->doc, owner) || pool_owns(pool, owner)) &&
        (dom_document_owns_node_storage(parent->doc, owner->items) || pool_owns(pool, owner->items));
}

static Array* dom_copy_nested_array(DomElement* parent, Array* source) {
    if (!dom_nested_array_owned(parent, source)) return nullptr;
    Input* input = parent->doc->input;
    Array* copy = array_arena(input->arena);
    if (!copy) return nullptr;
    copy->is_spreadable = source->is_spreadable;
    copy->is_js_arguments = source->is_js_arguments;
    copy->array_flags = source->array_flags;
    copy->map_kind = source->map_kind;
    if (array_has_native_lane(copy)) array_native_lane_clear(copy);
    copy->type = source->type;
    copy->data = source->data;
    copy->data_cap = source->data_cap;
    for (int64_t i = 0; i < source->length; i++) {
        array_append(copy, array_item_read(source, i), input->pool, input->arena);
        if (copy->length != i + 1) return nullptr;
    }
    return copy;
}

static int dom_copy_nested_path(DomElement* parent, Array* source, Array* target,
                                int depth, bool copy_path, Array** copy, Array** target_copy) {
    if (!source || depth > MAX_DOM_BUILD_DEPTH || source->length < 0 || source->is_ndim || source->is_view ||
            container_js_elements_kind(source) == JS_ELEMENTS_SPARSE_TAGGED ||
            (source->length && !source->items)) return -1;
    if (source == target) {
        if (!dom_nested_array_owned(parent, source)) return -1;
        if (!copy_path) return 1;
        *copy = dom_copy_nested_array(parent, source);
        *target_copy = *copy;
        return *copy ? 1 : -1;
    }
    for (int64_t i = 0; i < source->length; i++) {
        Item item = array_item_read(source, i);
        if (get_type_id(item) != LMD_TYPE_ARRAY) continue;
        Array* child_copy = nullptr;
        int found = dom_copy_nested_path(parent, item.array, target, depth + 1, copy_path,
                                         &child_copy, target_copy);
        if (found < 0) return -1;
        if (found) {
            if (!dom_nested_array_owned(parent, source)) return -1;
            if (!copy_path) return 1;
            *copy = dom_copy_nested_array(parent, source);
            if (!*copy) return -1;
            (*copy)->items[i] = {.array = child_copy};
            return 1;
        }
    }
    return 0;
}

static bool dom_prepare_nested_edit(DomElement* parent, Array* owner, int64_t top_index,
                                    Array** root_copy, Array** owner_copy) {
    // retain old paths for document snapshots and shared readers until publication.
    Element* backing = dom_element_to_element(parent);
    if (top_index < 0 || top_index > INT_MAX || top_index >= backing->length) return false;
    Item root = backing->items[top_index];
    return get_type_id(root) == LMD_TYPE_ARRAY &&
        dom_copy_nested_path(parent, root.array, owner, 0, root_copy && owner_copy,
                             root_copy, owner_copy) == 1;
}

static bool dom_publish_nested_edit(MarkEditor& editor, DomElement* parent,
                                    int64_t top_index, Array* root_copy) {
    Element* backing = dom_element_to_element(parent);
    Item result = editor.dom_replace_backing_child({.element = backing}, (int)top_index,
                                                    {.array = root_copy});
    return get_type_id(result) == LMD_TYPE_ELEMENT && result.element == backing;
}

static void dom_restore_backing_content(Element* backing, const Array& previous) {
    backing->items = previous.items;
    backing->length = previous.length;
    backing->capacity = previous.capacity;
    backing->extra = previous.extra;
}

static void dom_text_forget_removed_source(DomText* text) {
    // Only a borrowed Mark source loses its identity on removal. An owned
    // replacement stays with the live text through reinsertion or retirement.
    if (!text->owns_native_string() && !(text->node_flags & DOM_NODE_FLAG_TEXT_REINSERTABLE))
        text->native_string = nullptr;
}

// returns 1 after removal, 0 when there is no nested slot, and -1 on failure.
static int dom_remove_nested_backed_child(DomElement* parent, DomNode* child) {
    Array* owner = nullptr;
    int64_t index = -1, top_index = -1;
    int found = dom_find_nested_backing_in_parent(parent, child, &owner, &index, &top_index);
    if (found <= 0) return found;
    Array* root_copy = nullptr;
    Array* owner_copy = nullptr;
    if (!dom_prepare_nested_edit(parent, owner, top_index, &root_copy, &owner_copy)) return -1;
    Element* backing = dom_element_to_element(parent);
    Array previous = *(Array*)backing;
    MarkEditor editor(parent->doc, EDIT_MODE_INLINE);
    Item result = editor.array_delete({.array = owner_copy}, index);
    if (get_type_id(result) != LMD_TYPE_ARRAY || result.array != owner_copy ||
        !dom_publish_nested_edit(editor, parent, top_index, root_copy)) return -1;
    if (!((DomNode*)parent)->remove_child(child)) {
        dom_restore_backing_content(backing, previous);
        return -1;
    }
    if (child->is_text()) dom_text_forget_removed_source(child->as_text());
    if (child->is_comment()) child->as_comment()->native_element = nullptr;
    return 1;
}

// find a nested backing slot before the first directly backed following sibling.
static int dom_nested_insertion_position(DomElement* parent, DomNode* reference,
                                         Array** owner, int64_t* index, int64_t* top_index) {
    for (DomNode* candidate = reference; candidate; candidate = candidate->next_sibling) {
        if (dom_backed_node_index(parent, candidate) >= 0) return 0;
        int found = dom_find_nested_backing_in_parent(parent, candidate, owner, index, top_index);
        if (found > 0 && !dom_prepare_nested_edit(parent, *owner, *top_index, nullptr, nullptr)) return -1;
        if (found) return found;
    }
    return 0;
}

int64_t dom_backed_insertion_index(DomElement* parent, DomNode* reference) {
    if (!parent) return -1;
    int64_t index = dom_element_to_element(parent)->length;
    for (DomNode* candidate = reference; candidate; candidate = candidate->next_sibling) {
        index = dom_backed_node_index(parent, candidate);
        if (index >= 0) break;
    }
    return index < 0 ? dom_element_to_element(parent)->length : index;
}

bool dom_insert_detached_backed_element(DomElement* parent, DomElement* child, DomNode* reference) {
    if (!parent || !child || child->parent || !parent->doc || !parent->doc->input ||
        parent->is_synthetic() || child->is_synthetic() ||
        (reference && reference->parent != (DomNode*)parent)) return false;
    Array* nested = nullptr;
    int64_t nested_index = -1, top_index = -1;
    int position = dom_nested_insertion_position(parent, reference, &nested, &nested_index, &top_index);
    if (position < 0) return false;
    if (position > 0) {
        Array* root_copy = nullptr;
        Array* owner_copy = nullptr;
        if (!dom_prepare_nested_edit(parent, nested, top_index, &root_copy, &owner_copy)) return false;
        Element* backing = dom_element_to_element(parent);
        Array previous = *(Array*)backing;
        MarkEditor editor(parent->doc, EDIT_MODE_INLINE);
        Item result = editor.dom_array_insert({.array = owner_copy}, nested_index,
            {.element = dom_element_to_element(child)});
        if (get_type_id(result) != LMD_TYPE_ARRAY || result.array != owner_copy ||
                !dom_publish_nested_edit(editor, parent, top_index, root_copy)) return false;
        if (((DomNode*)parent)->insert_before(child, reference)) return true;
        dom_restore_backing_content(backing, previous);
        return false;
    }
    int64_t index = dom_backed_insertion_index(parent, reference);
    if (index < 0) return false;
    MarkEditor editor(parent->doc, EDIT_MODE_INLINE);
    Element* parent_backing = dom_element_to_element(parent);
    Item result = editor.dom_insert_child({.element = parent_backing}, (int)index,
                                           {.element = dom_element_to_element(child)});
    if (get_type_id(result) != LMD_TYPE_ELEMENT || result.element != parent_backing) {
        log_error("dom_insert_backed_element: inline insert changed backing identity");
        return false;
    }
    // backing order cannot locate a DOM-only reference such as a comment anchor.
    // relinking may already attach the child, so restore its exact native slot.
    if (child->parent == parent && child->next_sibling == reference) return true;
    if (child->parent && !child->parent->remove_child(child)) return false;
    return ((DomNode*)parent)->insert_before(child, reference);
}

bool dom_remove_backed_element_item(DomElement* parent, DomElement* child, int64_t child_index) {
    if (!parent || !child || child_index < 0 || !parent->doc || !parent->doc->input) return false;
    // A detached wrapper can still have an old Mark slot that must be removed.
    Element* parent_backing = dom_element_to_element(parent);
    MarkEditor editor(parent->doc, EDIT_MODE_INLINE);
    Item result = editor.dom_delete_child({.element = parent_backing}, (int)child_index);
    if (get_type_id(result) != LMD_TYPE_ELEMENT || result.element != parent_backing) {
        log_error("dom_remove_backed_element_item: inline delete changed backing identity");
        return false;
    }
    return true;
}

bool dom_remove_prepared_backed_child(DomElement* parent, DomNode* child) {
    if (!parent || !child || child->parent != parent) return false;
    if (dom_backed_node_index(parent, child) < 0) {
        int nested = dom_remove_nested_backed_child(parent, child);
        if (nested) return nested > 0;
    }
    if (!child->is_element()) {
        if (child->is_text()) {
            DomText* text = (DomText*)child;
            if (dom_backed_node_index(parent, child) >= 0) return dom_text_remove(text);
            // Its Mark slot may already be gone while the wrapper remains linked.
            return ((DomNode*)parent)->remove_child(child);
        }
        if (child->is_comment()) {
            if (dom_backed_node_index(parent, child) < 0) return ((DomNode*)parent)->remove_child(child);
            return dom_comment_remove((DomComment*)child);
        }
        return ((DomNode*)parent)->remove_child(child);
    }
    DomElement* child_elem = child->as_element();
    if (parent->is_synthetic() || !child_elem || child_elem->is_synthetic()) {
        return ((DomNode*)parent)->remove_child(child);
    }
    if (!parent->doc || !parent->doc->input) return false;
    int64_t child_index = dom_backed_node_index(parent, child_elem);
    if (child_index < 0) return ((DomNode*)parent)->remove_child(child);
    if (!dom_remove_backed_element_item(parent, child_elem, child_index)) return false;
    // MarkEditor updates backing, while the live wrapper still needs unlinking.
    return ((DomNode*)parent)->remove_child(child);
}

static bool dom_detach_text_for_insertion(DomText* text) {
    if (!text->parent) return true;
    DomElement* previous = text->parent->as_element();
    if (!previous) return false;
    String* native_string = text->native_string;
    // a synthetic destination still removes a backed source's Mark slot;
    // unlinking only its DOM chain resurrects the old text on the next edit.
    bool removed = previous->is_synthetic()
        ? previous->DomNode::remove_child(text) : dom_text_remove(text);
    if (removed && !text->native_string) text->native_string = lam::up(native_string);
    return removed;
}

bool dom_insert_prepared_backed_text(DomElement* parent, DomText* text,
                                      DomNode* ref_child) {
    if (!parent || !text || !text->native_string || !parent->doc ||
        !parent->doc->input || (ref_child && ref_child->parent != parent)) return false;

    // DocumentFragment nodes have no Element backing.  HTMX builds a
    // fragment in the main document and adopts text nodes from a parsed
    // response before splicing them into the target; sending that temporary
    // parent through MarkEditor reports "not an element" and drops the text.
    if (parent->is_synthetic()) {
        if (text->parent && text->parent != (DomNode*)parent &&
            !dom_detach_text_for_insertion(text)) return false;
        return ((DomNode*)parent)->insert_before((DomNode*)text, ref_child);
    }

    if (text->parent == (DomNode*)parent &&
            (ref_child == (DomNode*)text || text->next_sibling == ref_child)) return true;
    Array* preflight = nullptr;
    int64_t preflight_index = -1, preflight_top = -1;
    if (dom_nested_insertion_position(parent, ref_child, &preflight, &preflight_index, &preflight_top) < 0) return false;
    if (!dom_detach_text_for_insertion(text)) return false;
    String* native_string = text->native_string;

    Array* nested = nullptr;
    int64_t nested_index = -1, top_index = -1;
    int nested_position = dom_nested_insertion_position(parent, ref_child, &nested, &nested_index, &top_index);
    if (nested_position < 0) return false;
    Array* root_copy = nullptr;
    Array* owner_copy = nullptr;
    if (nested_position > 0 &&
            !dom_prepare_nested_edit(parent, nested, top_index, &root_copy, &owner_copy)) return false;
    int64_t insert_index = dom_element_to_element(parent)->length;
    if (ref_child && !nested_position) {
        insert_index = -1;
        for (DomNode* candidate = ref_child; candidate;
             candidate = candidate->next_sibling) {
            int64_t candidate_index = dom_backed_node_index(parent, candidate);
            if (candidate_index >= 0) {
                insert_index = candidate_index;
                break;
            }
        }
        if (insert_index < 0) {
            // DOM-only siblings are preserved by MarkEditor relinking; count
            // backed siblings before the reference to keep their relative order.
            insert_index = 0;
            for (DomNode* candidate = parent->first_child;
                 candidate && candidate != ref_child;
                 candidate = candidate->next_sibling) {
                if (dom_backed_node_index(parent, candidate) >= 0) {
                    insert_index++;
                }
            }
        }
    }

    MarkEditor editor(parent->doc, EDIT_MODE_INLINE);
    Element* parent_backing = dom_element_to_element(parent);
    Array previous = *(Array*)parent_backing;
    Item value = {.item = s2it(native_string)};
    Item result = nested_position > 0 ? editor.dom_array_insert({.array = owner_copy}, nested_index, value)
        : editor.dom_insert_child({.element = parent_backing}, (int)insert_index, value);
    if ((nested_position > 0 && (get_type_id(result) != LMD_TYPE_ARRAY || result.array != owner_copy ||
                                !dom_publish_nested_edit(editor, parent, top_index, root_copy))) ||
        (!nested_position && (get_type_id(result) != LMD_TYPE_ELEMENT || result.element != parent_backing))) {
        log_error("dom_insert_backed_text: inline insert changed backing identity");
        return false;
    }
    String* inserted_string = (nested_position > 0 ? owner_copy->items[nested_index]
        : parent_backing->items[insert_index]).get_string();
    if (!inserted_string) {
        log_error("dom_insert_backed_text: inserted backing child is not text");
        return false;
    }
    // MarkEditor may either clone the String or reuse it. Both paths can
    // relink a fresh wrapper, which must be replaced by the preserved live
    // node before completing this move; otherwise the same text is linked
    // twice after a retained transaction restore (D6.3.3).
    DomText* relinked = dom_find_text_child(parent, inserted_string);
    // Detached clone parents have no live tree for MarkEditor to relink.
    // The verified backing child is linked through the DOM chain below.
    if (text->native_string != inserted_string) {
        if (text->owns_native_string()) {
            dom_text_release_retired_storage(parent->doc, text);
        }
        text->native_string = lam::up(inserted_string);
        text->text = lam::up(inserted_string->chars);
        text->length = inserted_string->len;
        text->set_owns_native_string(false);
    }
    dom_node_set_backing_value(parent->doc, text,
        Item{.item = s2it(inserted_string)});
    if (relinked && relinked != text) {
        if (!((DomNode*)parent)->insert_before(text, relinked) ||
            !((DomNode*)parent)->remove_child(relinked)) {
            return false;
        }
    }
    if (text->parent != (DomNode*)parent) {
        // MarkEditor can update the backing list before the wrapper relink;
        // complete the DOM-side link without creating a second Mark string.
        if (((DomNode*)parent)->insert_before((DomNode*)text, ref_child)) return true;
        if (nested_position > 0) {
            dom_restore_backing_content(parent_backing, previous);
        }
        return false;
    }
    bool at_requested_position = ref_child
        ? text->next_sibling == ref_child
        : parent->last_child == (DomNode*)text;
    if (!at_requested_position) {
        // Backing relink ignores layout-only pseudos, so restore the requested
        // live-DOM position without editing the already-correct Mark order.
        if (!((DomNode*)parent)->remove_child((DomNode*)text)) return false;
        return ((DomNode*)parent)->insert_before((DomNode*)text, ref_child);
    }
    return true;
}

extern "C" const char* dom_document_preferred_languages(void* document) {
    DomDocument* doc = (DomDocument*)document;
    if (!doc) return "";
    if (!doc->services.preferred_languages) doc->services.preferred_languages = dom_platform_preferred_languages();
    return doc->services.preferred_languages ? doc->services.preferred_languages : "";
}

bool dom_svg_tag_is(DomElement* elem, const char* tag) {
    return tag && dom_element_is_svg(elem) && str_icmp_cstr(elem->local_name(), tag) == 0;
}

extern "C" bool dom_svg_element_is_eligible(void* element) {
    DomElement* elem = (DomElement*)element;
    if (!dom_element_is_svg(elem)) return false;
    // conditional attributes on never-rendered definitions do not disable their referenced contents.
    static const char* const definitions[] = {"defs", "symbol", "clipPath", "mask", "marker", "pattern",
        "linearGradient", "radialGradient", "filter", "style", "script", "title", "desc", "metadata"};
    for (const char* name : definitions) if (dom_svg_tag_is(elem, name)) return true;
    if (elem->has_attribute("requiredExtensions")) return false;
    const char* languages = elem->get_attribute("systemLanguage");
    // HTML's empty attribute value is stored as Lambda null, but its presence still fails the test.
    if (!languages && elem->has_attribute("systemLanguage")) languages = "";
    return dom_svg_conditions_match(nullptr, languages,
        dom_document_preferred_languages(elem->doc));
}

extern "C" void* dom_svg_switch_selected_child(void* element) {
    DomElement* elem = (DomElement*)element; if (!elem) return nullptr;
    for (DomNode* child = elem->first_child; child; child = child->next_sibling)
        if (child->is_element() && dom_svg_element_is_eligible(child)) return child;
    return nullptr;
}

extern "C" bool dom_svg_conditions_match(const char* extensions, const char* languages, const char* preferences) {
    // no proprietary SVG extensions are implemented; an authored requirement (including empty) fails.
    if (extensions) return false;
    if (!languages) return true;
    for (const char* language = languages; *language;) {
        const char* end = strchr(language, ','); if (!end) end = language + strlen(language);
        while (language < end && str_char_is_ascii_space(*language)) language++;
        const char* trimmed = end;
        while (trimmed > language && str_char_is_ascii_space(trimmed[-1])) trimmed--;
        size_t length = (size_t)(trimmed - language);
        for (const char* preference = preferences ? preferences : ""; *preference;) {
            const char* next = strchr(preference, ','); if (!next) next = preference + strlen(preference);
            while (preference < next && str_char_is_ascii_space(*preference)) preference++;
            const char* finish = next;
            while (finish > preference && str_char_is_ascii_space(finish[-1])) finish--;
            size_t prefix = (size_t)(finish - preference);
            // SVG2 §5.7.5: the preferred tag is the prefix, followed by a hyphen boundary.
            if (prefix && length >= prefix && str_icmp(language, prefix, preference, prefix) == 0 &&
                (length == prefix || language[prefix] == '-')) return true;
            preference = *next ? next + 1 : next;
        }
        language = *end ? end + 1 : end;
    }
    return false;
}

DomElement* dom_find_element_by_id(DomElement* root, const char* id) {
    if (!root || !id) return nullptr;
    if (root->id && strcmp(root->id, id) == 0) return root;

    DomNode* child = root->first_child;
    while (child) {
        if (child->is_element()) {
            DomElement* found = dom_find_element_by_id(child->as_element(), id);
            if (found) return found;
        }
        child = child->next_sibling;
    }
    return nullptr;
}

DomNode* dom_source_inclusive_ancestor(DomNode* node) {
    // generated table boxes participate in layout, never CSS or DOM ancestry.
    while (node && node->is_element() && node->as_element()->is_table_fixup()) {
        node = node->parent;
    }
    return node;
}

DomDocument* dom_node_ancestor_document(DomNode* node) {
    // registered character data keeps its owner while detached; layout-only nodes can borrow a parent's.
    while (node && !node->doc) node = node->parent;
    return node ? node->doc.get() : nullptr;
}

DomNode* dom_source_parent(DomNode* node) {
    return dom_source_inclusive_ancestor(node ? node->parent.get() : nullptr);
}

static bool dom_is_table_wrapper(DomNode* node) {
    return node && node->is_element() && node->as_element()->is_table_fixup();
}

DomNode* dom_source_child(DomElement* element, bool first) {
    DomNode* child = element ? (first ? element->first_child.get() : element->last_child.get()) : nullptr;
    while (child) {
        if (!dom_is_generated_pseudo_node(child)) return child;
        if (dom_is_table_wrapper(child)) {
            DomNode* nested = dom_source_child(child->as_element(), first);
            if (nested) return nested;
        }
        child = first ? child->next_sibling.get() : child->prev_sibling.get();
    }
    return nullptr;
}

DomNode* dom_source_sibling(DomNode* node, bool forward) {
    // anonymous table boxes must not split the source sibling list after layout.
    DomNode* sibling = node ? (forward ? node->next_sibling.get() : node->prev_sibling.get()) : nullptr;
    while (true) {
        while (sibling) {
            if (!dom_is_generated_pseudo_node(sibling)) return sibling;
            if (dom_is_table_wrapper(sibling)) {
                DomNode* nested = dom_source_child(sibling->as_element(), forward);
                if (nested) return nested;
            }
            sibling = forward ? sibling->next_sibling.get() : sibling->prev_sibling.get();
        }
        node = node ? node->parent.get() : nullptr;
        if (!dom_is_table_wrapper(node)) return nullptr;
        sibling = forward ? node->next_sibling.get() : node->prev_sibling.get();
    }
}

DomNode* dom_source_tree_root(DomNode* node) {
    if (!node) return nullptr;
    while (DomNode* parent = dom_source_parent(node)) node = parent;
    return node;
}

DomNode* dom_source_next_in_tree(DomNode* root, DomNode* node) {
    DomElement* element = node ? node->as_element() : nullptr;
    // The retained HTML template's physical children belong to its content fragment.
    if (element && !dom_element_is_html_tag(element, MARKUP_NAME_TEMPLATE)) {
        if (DomNode* child = dom_source_child(element, true)) return child;
    }
    for (; node && node != root; node = dom_source_parent(node)) {
        if (DomNode* sibling = dom_source_sibling(node, true)) return sibling;
    }
    return nullptr;
}

DomElement* dom_find_source_element_by_id(DomNode* root, const char* id) {
    if (!id || !*id) return nullptr;
    for (DomNode* node = root; node; node = dom_source_next_in_tree(root, node)) {
        DomElement* element = node->as_element();
        if (element && element->id && strcmp(element->id, id) == 0) return element;
    }
    return nullptr;
}

DomElement* dom_find_source_element_by_id(DomNode* root, StrView id) {
    if (!id.str || !id.length) return nullptr;
    // the ordinary ID cache contains selector-compatible names. Search raw values for NUL queries.
    bool contains_nul = memchr(id.str, 0, id.length) != nullptr;
    for (DomNode* node = root; node; node = dom_source_next_in_tree(root, node)) {
        DomElement* element = node->as_element();
        if (!element) continue;
        if (!contains_nul) {
            if (element->id && strncmp(element->id, id.str, id.length) == 0 &&
                element->id[id.length] == '\0') return element;
        } else if (!element->id) {
            StrView value = element->get_attribute_view("id");
            if (strview_eq(&value, &id)) return element;
        }
    }
    return nullptr;
}

DomElement* dom_details_first_summary(DomElement* details) {
    for (DomNode* child = dom_source_child(details, true); child; child = dom_source_sibling(child, true)) {
        DomElement* element = child->as_element();
        if (dom_element_is_html_tag(element, MARKUP_NAME_SUMMARY)) return element;
    }
    return nullptr;
}

void dom_collect_text_content(DomNode* node, StrBuf* output) {
    if (!node || !output || dom_is_generated_pseudo_node(node)) return;
    if (DomText* text = node->as_text()) {
        if (text->text && text->length > 0) strbuf_append_str_n(output, text->text, text->length);
        return;
    }
    if (DomElement* element = node->as_element()) {
        for (DomNode* child = dom_source_child(element, true); child;
             child = dom_source_sibling(child, true)) {
            dom_collect_text_content(child, output);
        }
    }
}

static void dom_mark_dirty_subtree(DomNode* root) {
    if (!root) return;

    root->layout_dirty = true;
    if (root->is_element()) {
        DomElement* elem = root->as_element();
        // generated table roles survive an ancestor style mutation; no authored
        // declaration exists from which a later reflow could reconstruct them.
        if (!elem->is_table_fixup()) elem->set_styles_resolved(false);
        for (DomNode* child = elem->first_child; child; child = child->next_sibling) {
            dom_mark_dirty_subtree(child);
        }
    }
}

void dom_mark_dirty_ancestors(DomNode* node) {
    for (DomNode* cur = node; cur; cur = dom_shadow_including_parent(cur)) {
        cur->layout_dirty = true;
        if (cur->is_element()) {
            DomElement* elem = cur->as_element();
            if (!elem->is_table_fixup()) elem->set_styles_resolved(false);
        }
    }
}

extern "C" void dom_invalidate_layout_subtree(void* node) {
    DomNode* root = (DomNode*)node;
    dom_mark_dirty_subtree(root);
    dom_mark_dirty_ancestors(root);
}

// An inline <svg> and a paint layer are painted from a cached raster while their subtree
// is unchanged (render_svg_inline.cpp, render_paint_layer.cpp). Any mutation at or below
// such a root, including the removal side of a move (reached through `parent`), advances
// its generation. `moves_only` marks a non-inherited presentation write, which leaves its
// own target's layer content unchanged.
void dom_layer_note_mutation(DomNode* node, bool moves_only) {
    for (DomNode* cur = node; cur; cur = dom_shadow_including_parent(cur)) {
        if (cur->is_element() && !(moves_only && cur == node)) cur->as_element()->layer_generation++;
    }
}

extern "C" void dom_svg_invalidate_presentation(void* opaque) {
    DomNode* node = (DomNode*)opaque;
    if (!node || !node->is_element()) return;
    // sampled paint changes expire SVG queries and layers without changing authored DOM.
    DomDocument* document = node->as_element()->doc;
    if (document) document->style_query_epoch++;
    dom_layer_note_mutation(node);
}

DomElement* dom_parent_element(DomElement* element) {
    DomNode* parent_node = dom_source_parent(element);
    DomElement* parent = parent_node ? parent_node->as_element() : nullptr;
    // ordinary parents have no shadow host and need no tag name lookup.
    DomElement* host = parent ? parent->shadow_host_element() : nullptr;
    const char* name = host ? parent->tag_name() : nullptr;
    if (name && name[0] == '#' && strcmp(name, "#document-fragment") == 0) {
        // CSS Shadow DOM: a shadow fragment inherits the host's computed style;
        // projected light-DOM nodes must not fall back to UA defaults.
        return host;
    }
    return parent;
}

static const char* dom_element_stored_attribute(DomElement* element, const char* key,
                                                size_t* value_length = nullptr);
static Item extract_element_attribute_item(Element* element, const char* name);

static constexpr char HTML_NAMESPACE_URI[] = "http://www.w3.org/1999/xhtml";

static NamePool* dom_name_pool(const DomDocument* doc) {
    return doc && doc->input ? doc->input->name_pool : nullptr;
}

static const char* dom_html_namespace_uri(const DomDocument* doc) {
    return doc && doc->services.html_namespace_uri ? doc->services.html_namespace_uri.get() : HTML_NAMESPACE_URI;
}

static const char* dom_empty_namespace_uri(const DomDocument* doc) {
    return doc && doc->services.empty_namespace_uri ? doc->services.empty_namespace_uri.get() : "";
}

static const char* dom_intern_namespace_uri(const DomDocument* doc, const char* uri) {
    if (!uri || !*uri) return dom_empty_namespace_uri(doc);
    if (!strcmp(uri, HTML_NAMESPACE_URI)) return dom_html_namespace_uri(doc);
    String* name = namespace_uri_intern(dom_name_pool(doc), uri);
    return name ? name->chars : nullptr;
}

static const char* dom_resolved_namespace_uri(const DomElement* element, const char* uri) {
    if (!uri) return nullptr;
    const char* canonical = dom_intern_namespace_uri(element->storage_owner(), uri);
    return canonical ? canonical : uri;
}

static bool is_namespace_uri_attribute(const char* key) {
    return key[0] == '_' && !strcmp(key, "__lambda_ns_uri");
}

static const char* tag_local_suffix(const char* spelling) {
    const char* colon = strchr(spelling, ':');
    return colon ? colon + 1 : nullptr;
}

static const char* direct_namespace_uri(const DomElement* element) {
    if (element->flag(ELMT_FLAG_HTML_NAMESPACE)) return dom_html_namespace_uri(element->doc);
    return element->ext ? element->ext->namespace_uri.get() : nullptr;
}

static bool clear_direct_namespace_uri(DomElement* element) {
    if (!element->flag(ELMT_FLAG_HTML_NAMESPACE) && (!element->ext || !element->ext->namespace_uri))
        return false;
    element->set_flag(ELMT_FLAG_HTML_NAMESPACE, false);
    if (element->ext) element->ext->namespace_uri = nullptr;
    if (element->ext && element->ext->empty()) element->release_ext();
    return true;
}

static bool set_direct_namespace_uri(DomElement* element, const char* uri) {
    bool html = !strcmp(uri, HTML_NAMESPACE_URI);
    if (!html) {
        const char* canonical = dom_intern_namespace_uri(element->storage_owner(), uri);
        if (!canonical) return false;
        DomStyleExt* slots = element->ensure_ext();
        if (!slots) return false;
        slots->namespace_uri = lam::up(canonical);
    } else if (element->ext && element->ext->namespace_uri) {
        clear_direct_namespace_uri(element);
    }
    // the flags and sidecar retain the expanded namespace after reparenting.
    element->set_flag(ELMT_FLAG_HTML_NAMESPACE, html);
    return true;
}

static const char* dom_element_namespace_binding(DomElement* element, const char* prefix, size_t length) {
    if (!element) return nullptr;
    if (length == 3 && !memcmp(prefix, "xml", 3))
        return dom_resolved_namespace_uri(element, "http://www.w3.org/XML/1998/namespace");
    if (length == 5 && !memcmp(prefix, "xmlns", 5))
        return dom_resolved_namespace_uri(element, "http://www.w3.org/2000/xmlns/");
    char declaration[128] = "xmlns";
    StrBuf* extended = nullptr;
    const char* key = declaration;
    if (length) {
        if (length <= sizeof(declaration) - 7) {
            declaration[5] = ':'; memcpy(declaration + 6, prefix, length); declaration[6 + length] = '\0';
        } else {
            extended = strbuf_new();
            if (!extended) return nullptr;
            strbuf_append_str(extended, "xmlns:"); strbuf_append_str_n(extended, prefix, length); key = extended->str;
        }
    }
    // preserve an explicit default-namespace reset separately from an absent declaration.
    const char* result = nullptr;
    for (DomNode* node = element; node; node = node->parent) {
        if (!node->is_element()) continue;
        result = dom_element_stored_attribute(node->as_element(), key);
        if (result) break;
    }
    if (extended) strbuf_free(extended);
    return dom_resolved_namespace_uri(element, result);
}

const char* dom_element_lookup_namespace_uri(DomElement* element, const char* prefix) {
    if (!element) return nullptr;
    size_t prefix_length = prefix ? strlen(prefix) : 0;
    if (!prefix_length) prefix = nullptr;
    if (prefix && (!strcmp(prefix, "xml") || !strcmp(prefix, "xmlns")))
        return dom_element_namespace_binding(element, prefix, prefix_length);
    for (DomElement* current = element; current; current = dom_parent_element(current)) {
        // native fragments use element storage but are not a DOM parentElement.
        const char* tag_name = current->tag_name();
        if (!tag_name || tag_name[0] == '#') return nullptr;
        const char* colon = strchr(tag_name, ':');
        bool has_prefix = colon && !strcmp(current->local_name(), colon + 1);
        bool matches = prefix ? has_prefix && (size_t)(colon - tag_name) == prefix_length &&
            !memcmp(tag_name, prefix, prefix_length) : !has_prefix;
        const char* uri = dom_element_namespace_uri(current);
        // an element's expanded name precedes declarations, including names created without xmlns attributes.
        if (matches && uri && *uri) return uri;
        uri = dom_element_attribute_value_ns(current, "http://www.w3.org/2000/xmlns/",
            prefix ? prefix : "xmlns");
        if (uri) return *uri ? dom_resolved_namespace_uri(element, uri) : nullptr;
    }
    return nullptr;
}

const char* dom_element_namespace_uri(DomElement* element) {
    const char* spelling = element ? element->tag_name() : nullptr;
    if (!spelling) return dom_empty_namespace_uri(element ? element->storage_owner() : nullptr);
    if (!element->is_synthetic()) {
        const TypeElmt* type = (const TypeElmt*)dom_element_to_element(element)->type;
        if (type && type->ns && type->ns->original) return type->ns->original;
    }
    const char* uri = dom_element_stored_attribute(element, "__lambda_ns_uri");
    if (uri) return uri;
    const char* colon = strchr(spelling, ':');
    bool parsed_html = element->doc && !element->doc->xml_document &&
        element->doc->page_kind == DOM_PAGE_KIND_HTML;
    if (!parsed_html) {
        if (colon == spelling) return dom_empty_namespace_uri(element->storage_owner());
        uri = dom_element_namespace_binding(element, spelling, colon ? (size_t)(colon - spelling) : 0);
        if (uri) return uri;
        if (colon || (element->doc && element->doc->xml_document))
            return dom_empty_namespace_uri(element->storage_owner());
    }
    for (DomNode* node = element; node; node = node->parent) {
        if (!node->is_element()) continue;
        DomElement* ancestor = node->as_element();
        const char* ancestor_name = ancestor->tag_name();
        if (!ancestor_name) continue;
        // SVG HTML integration points stop inherited SVG namespace membership.
        if (node != element &&
            (str_icmp_cstr(ancestor_name, "foreignObject") == 0 ||
             str_icmp_cstr(ancestor_name, "desc") == 0 ||
             str_icmp_cstr(ancestor_name, "title") == 0)) break;
        if (str_icmp_cstr(ancestor_name, "svg") == 0)
            return dom_resolved_namespace_uri(element, "http://www.w3.org/2000/svg");
        if (str_icmp_cstr(ancestor_name, "math") == 0)
            return dom_resolved_namespace_uri(element, "http://www.w3.org/1998/Math/MathML");
    }
    return dom_html_namespace_uri(element->doc);
}

bool dom_element_is_svg(DomElement* element) {
    const char* uri = dom_element_namespace_uri(element);
    return uri && strcmp(uri, "http://www.w3.org/2000/svg") == 0;
}

NameId dom_element_html_tag(DomElement* element) {
    if (!element || strcmp(dom_element_namespace_uri(element), "http://www.w3.org/1999/xhtml")) return 0;
    // HTML element types use the case-sensitive local name, independent of an XML prefix.
    const char* local = element->local_name();
    return well_known_name_id({local, strlen(local)});
}

bool dom_element_is_html_tag(DomElement* element, NameId tag) {
    if (!element || !tag) return false;
    // known markup already carries its local-name identity; reject unrelated
    // tags without repeatedly probing private namespace attributes.
    if (element->tag_id && element->tag_id != tag) return false;
    // the local name rejects nearly every element before the namespace walks
    // its ancestors; flat-tree and style predicates ask this per ancestor.
    const char* local = element->local_name();
    return well_known_name_id({local, strlen(local)}) == tag &&
        !strcmp(dom_element_namespace_uri(element), "http://www.w3.org/1999/xhtml");
}

bool dom_custom_element_name_is_valid(StrView name) {
    if (name.length < 2 || name.str[0] < 'a' || name.str[0] > 'z' ||
        !memchr(name.str, '-', name.length)) return false;
    for (size_t index = 1; index < name.length;) {
        uint32_t ch;
        int width = utf8_decode(name.str + index, name.length - index, &ch);
        if (width <= 0) return false;
        // PotentialCustomElementName excludes uppercase ASCII and gaps in the XML ranges.
        if (!(ch == '-' || ch == '.' || ch == '_' || ch == 0xb7 ||
              (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
              (ch >= 0xc0 && ch <= 0xd6) || (ch >= 0xd8 && ch <= 0xf6) ||
              (ch >= 0xf8 && ch <= 0x37d) || (ch >= 0x37f && ch <= 0x1fff) ||
              (ch >= 0x200c && ch <= 0x200d) || (ch >= 0x203f && ch <= 0x2040) ||
              (ch >= 0x2070 && ch <= 0x218f) || (ch >= 0x2c00 && ch <= 0x2fef) ||
              (ch >= 0x3001 && ch <= 0xd7ff) || (ch >= 0xf900 && ch <= 0xfdcf) ||
              (ch >= 0xfdf0 && ch <= 0xfffd) || (ch >= 0x10000 && ch <= 0xeffff)))
            return false;
        index += width;
    }
    static const char* const reserved[] = {
        "annotation-xml", "color-profile", "font-face", "font-face-src",
        "font-face-uri", "font-face-format", "font-face-name", "missing-glyph",
    };
    for (const char* word : reserved)
        if (strlen(word) == name.length && memcmp(word, name.str, name.length) == 0) return false;
    return true;
}

bool dom_html_shadow_host_name(const char* name) {
    StrView local = {name, strlen(name)};
    switch (well_known_name_id(local)) {
        case MARKUP_NAME_ARTICLE: case MARKUP_NAME_ASIDE: case MARKUP_NAME_BLOCKQUOTE:
        case MARKUP_NAME_BODY: case MARKUP_NAME_DIV: case MARKUP_NAME_FOOTER:
        case MARKUP_NAME_H1: case MARKUP_NAME_H2: case MARKUP_NAME_H3: case MARKUP_NAME_H4:
        case MARKUP_NAME_H5: case MARKUP_NAME_H6: case MARKUP_NAME_HEADER: case MARKUP_NAME_MAIN:
        case MARKUP_NAME_NAV: case MARKUP_NAME_P: case MARKUP_NAME_SECTION: case MARKUP_NAME_SPAN:
            return true;
        default:
            return dom_custom_element_name_is_valid(local);
    }
}

DomNamespacedAttribute* dom_element_namespaced_attributes(DomElement* element) {
    return element && element->attribute_cache() ? element->attribute_cache()->namespaced_attributes.get() : nullptr;
}

bool dom_element_record_namespaced_attribute(DomElement* element,
    const char* namespace_uri, const char* qualified_name, const char* value) {
    return dom_element_record_namespaced_attribute(element, namespace_uri, qualified_name,
        value ? strview_from_cstr(value) : StrView{});
}

bool dom_element_record_namespaced_attribute(DomElement* element,
    const char* namespace_uri, const char* qualified_name, StrView value) {
    if (!element || !element->doc || !namespace_uri ||
        !qualified_name || !*qualified_name) return false;
    const char* colon = strrchr(qualified_name, ':');
    const char* local = *namespace_uri && colon
        ? colon + 1 : qualified_name;
    DomAttributeCache* ext = element->ensure_attribute_cache();
    if (!ext) return false;
    Pool* pool = element->storage_pool();
    for (DomNamespacedAttribute* attr = ext->namespaced_attributes;
         attr; attr = attr->next) {
        if (attr->active && strcmp(attr->namespace_uri, namespace_uri) == 0 &&
            strcmp(attr->local_name, local) == 0) {
            if (strcmp(attr->qualified_name, qualified_name) == 0 &&
                (bool)attr->value == (value.str != nullptr) &&
                str_eq(attr->value, attr->value_length, value.str, value.length)) return true;
            char* name_copy = pool_strdup(pool, qualified_name);
            char* value_copy = value.str ? pool_dup_n(pool, value.str, value.length) : nullptr;
            if (!name_copy || (value.str && !value_copy)) return false;
            attr->qualified_name = lam::own(name_copy);
            attr->value = lam::own(value_copy);
            attr->value_length = value.length;
            attr->active = true;
            return attr->active;
        }
    }
    const char* canonical_uri = dom_intern_namespace_uri(element->storage_owner(), namespace_uri);
    if (!canonical_uri) return false;
    DomNamespacedAttribute* attr = (DomNamespacedAttribute*)pool_calloc(
        pool, sizeof(DomNamespacedAttribute));
    if (!attr) return false;
    attr->namespace_uri = lam::up(canonical_uri);
    attr->local_name = lam::own(pool_strdup(pool, local));
    attr->qualified_name = lam::own(pool_strdup(pool, qualified_name));
    attr->value = lam::own(value.str ? pool_dup_n(pool, value.str, value.length) : nullptr);
    attr->value_length = value.length;
    if (!attr->local_name || !attr->qualified_name || (value.str && !attr->value)) return false;
    attr->active = true;
    lam::Own<DomNamespacedAttribute>* tail = &ext->namespaced_attributes;
    while (*tail) tail = &(*tail)->next;
    *tail = lam::own(attr);
    return true;
}

void dom_element_remove_namespaced_attribute(DomElement* element,
    const char* namespace_uri, const char* local_name) {
    if (!namespace_uri || !local_name) return;
    for (DomNamespacedAttribute* attr = dom_element_namespaced_attributes(element);
         attr; attr = attr->next) {
        if (attr->active && strcmp(attr->namespace_uri, namespace_uri) == 0 &&
            strcmp(attr->local_name, local_name) == 0) {
            attr->active = false;
            return;
        }
    }
}

static DomNamespacedAttribute* dom_element_find_namespaced_attribute(DomElement* element,
    const char* namespace_uri, const char* local_name) {
    if (!namespace_uri || !local_name) return nullptr;
    for (DomNamespacedAttribute* attr = dom_element_namespaced_attributes(element);
         attr; attr = attr->next) {
        if (attr->active && strcmp(attr->namespace_uri, namespace_uri) == 0 &&
            strcmp(attr->local_name, local_name) == 0) return attr;
    }
    return nullptr;
}

const char* dom_element_get_namespaced_attribute(DomElement* element,
    const char* namespace_uri, const char* local_name) {
    DomNamespacedAttribute* attr = dom_element_find_namespaced_attribute(element, namespace_uri, local_name);
    return attr ? attr->value.get() : nullptr;
}

const char* dom_element_attribute_namespace_uri(DomElement* element,
    const char* qualified_name, const char** local_name) {
    if (!element || !qualified_name || !local_name) return nullptr;
    for (DomNamespacedAttribute* attr = dom_element_namespaced_attributes(element);
         attr; attr = attr->next) {
        if (attr->active && strcmp(attr->qualified_name, qualified_name) == 0) {
            *local_name = attr->local_name;
            return attr->namespace_uri;
        }
    }
    if (!element->is_synthetic()) {
        const ShapeEntry* field = markup_attribute_field((TypeMap*)dom_element_to_element(element)->type, qualified_name);
        if (field && field->ns) {
            *local_name = field->name->str;
            return field->ns->original;
        }
    }
    const char* colon = strchr(qualified_name, ':');
    *local_name = qualified_name;
    if (!element->doc || element->doc->xml_document || element->doc->page_kind != DOM_PAGE_KIND_HTML) {
        if (!colon) return strcmp(qualified_name, "xmlns") == 0
            ? dom_resolved_namespace_uri(element, "http://www.w3.org/2000/xmlns/")
            : dom_empty_namespace_uri(element->storage_owner());
        *local_name = colon + 1;
        return dom_element_namespace_binding(element, qualified_name, (size_t)(colon - qualified_name));
    }
    // HTML parsing assigns namespaces only to the foreign-attribute adjustment table.
    const char* element_uri = dom_element_namespace_uri(element);
    if (strcmp(element_uri, "http://www.w3.org/2000/svg") == 0 ||
        strcmp(element_uri, "http://www.w3.org/1998/Math/MathML") == 0) {
        const char* uri = nullptr;
        if (strcmp(qualified_name, "xml:lang") == 0 || strcmp(qualified_name, "xml:base") == 0 ||
            strcmp(qualified_name, "xml:space") == 0) uri = "http://www.w3.org/XML/1998/namespace";
        else if (strcmp(qualified_name, "xlink:actuate") == 0 || strcmp(qualified_name, "xlink:arcrole") == 0 ||
            strcmp(qualified_name, "xlink:href") == 0 || strcmp(qualified_name, "xlink:role") == 0 ||
            strcmp(qualified_name, "xlink:show") == 0 || strcmp(qualified_name, "xlink:title") == 0 ||
            strcmp(qualified_name, "xlink:type") == 0) uri = "http://www.w3.org/1999/xlink";
        else if (strcmp(qualified_name, "xmlns") == 0 || strcmp(qualified_name, "xmlns:xlink") == 0)
            uri = "http://www.w3.org/2000/xmlns/";
        if (uri) {
            if (colon) *local_name = colon + 1;
            return dom_resolved_namespace_uri(element, uri);
        }
    }
    return dom_empty_namespace_uri(element->storage_owner());
}

// DOM bridge diagnostics are emitted per node during document construction.
#define log_debug(...) log_trace(__VA_ARGS__)

void element_dom_map_remove(HashMap* map, Element* elem);
DomElement* element_dom_map_lookup(HashMap* map, Element* elem);
static void dom_element_clear_synthetic_attributes(DomElement* element);

bool dom_document_owns_node_storage(DomDocument* doc, const void* storage) {
    if (!doc || !storage) return false;
    return (doc->input && doc->input->arena && arena_owns(doc->input->arena, storage)) ||
        (doc->node_arena && arena_owns(doc->node_arena, storage));
}

extern "C" __attribute__((weak)) void svg_unregister_image_resolvers_for_tree(Element* root) {
    (void)root;
}

bool dom_subtree_contains_node(DomNode* root, DomNode* target) {
    if (!root || !target) return false;
    if (root == target) return true;
    if (!root->is_element()) return false;

    DomElement* element = root->as_element();
    for (DomNode* child = element->first_child; child; child = child->next_sibling) {
        if (dom_subtree_contains_node(child, target)) return true;
    }
    return false;
}

DomElement* dom_shadow_root(DomNode* node) {
    node = dom_source_tree_root(node);
    DomElement* root = node ? node->as_element() : nullptr;
    return root && root->shadow_host_element() ? root : nullptr;
}

static bool dom_is_html_slot(DomElement* element) {
    return dom_element_is_html_tag(element, MARKUP_NAME_SLOT);
}

bool dom_node_is_slottable(DomNode* node) {
    return node && (node->is_text() || dom_is_css_element_child(node));
}

static bool dom_named_slot_matches(DomElement* slot, DomNode* child) {
    if (!dom_node_is_slottable(child)) return false;
    const char* name = dom_element_attribute_value_ns(slot, "", "name");
    if (!name) name = "";
    if (child->is_text()) return !*name;
    const char* assigned = dom_element_attribute_value_ns(child->as_element(), "", "slot");
    return strcmp(name, assigned ? assigned : "") == 0;
}

DomElement* dom_shadow_first_matching_slot(DomNode* root, const char* name) {
    // named assignment uses source tree order, excluding inert template contents and generated boxes.
    for (DomNode* node = root; node; node = dom_source_next_in_tree(root, node)) {
        DomElement* element = node->as_element();
        if (dom_is_html_slot(element)) {
            const char* candidate = dom_element_attribute_value_ns(element, "", "name");
            if (strcmp(candidate ? candidate : "", name ? name : "") == 0) return element;
        }
    }
    return nullptr;
}

struct DomManualSlotLink {
    lam::Up<DomElement> slot;
    lam::Up<DomNode> node;
    lam::Up<DomManualSlotLink> previous;
    lam::Own<DomManualSlotLink> next;
};

// slots own ordered links; this reverse index covers only participants in manual assignment.
struct DomSlotEndpoint {
    DomNode* node;
    DomManualSlotLink* assignment;
    unsigned reservations;
};
using DomSlotEndpoints = TypedHashMap<DomSlotEndpoint,
    HashMapPointerMemberKeyOps<DomSlotEndpoint, &DomSlotEndpoint::node>>;

static DomSlotEndpoint* dom_slot_endpoint(DomDocument* doc, DomNode* node) {
    return doc && doc->services.manual_slot_endpoints && node
        ? DomSlotEndpoints::get(doc->services.manual_slot_endpoints, {node}) : nullptr;
}

static bool dom_slot_reserve_endpoint(DomDocument* doc, DomNode* node) {
    DomSlotEndpoint* endpoint = dom_slot_endpoint(doc, node);
    if (!endpoint) {
        auto& entries = doc->services.manual_slot_endpoints;
        if (!entries) entries = lam::own(DomSlotEndpoints::create(0));
        if (!entries) return false;
        DomSlotEndpoints::set(entries, {node, nullptr, 1});
        return !DomSlotEndpoints::oom(entries);
    }
    ++endpoint->reservations;
    return true;
}

static void dom_slot_prune_endpoint(DomDocument* doc, DomNode* node) {
    DomSlotEndpoint* endpoint = dom_slot_endpoint(doc, node);
    if (!endpoint || endpoint->assignment || endpoint->reservations) return;
    DomElement* slot = node->as_element();
    if (node->doc == doc && slot && slot->rare_ext && slot->rare_ext->manual_slot_first) return;
    DomSlotEndpoints::erase(doc->services.manual_slot_endpoints, {node});
}

static void dom_slot_end_reservation(DomDocument* doc, DomNode* node) {
    --dom_slot_endpoint(doc, node)->reservations;
    dom_slot_prune_endpoint(doc, node);
}

static DomManualSlotLink* dom_manual_slot_link(DomDocument* doc, DomNode* node) {
    DomSlotEndpoint* endpoint = dom_slot_endpoint(doc, node);
    return endpoint ? endpoint->assignment : nullptr;
}

static void dom_manual_slot_unlink(DomManualSlotLink* link) {
    if (!link) return;
    DomStyleRareExt* state = link->slot->rare_ext;
    if (link->previous) link->previous->next = link->next;
    else state->manual_slot_first = link->next;
    if (link->next) link->next->previous = link->previous;
    else state->manual_slot_last = link->previous;
    DomNode* node = link->node;
    dom_slot_endpoint(node->doc, node)->assignment = nullptr;
    dom_slot_prune_endpoint(node->doc, node);
    dom_slot_prune_endpoint(link->slot->doc, link->slot);
    mem_free(link);
}

void dom_slot_release_manual_links(DomNode* node) {
    // Links are weak on both ends. Retirement and document teardown unlink
    // them before either endpoint can recycle, including across adoption.
    dom_manual_slot_unlink(dom_manual_slot_link(node->doc, node));
    DomElement* element = node->as_element();
    while (element && element->rare_ext && element->rare_ext->manual_slot_first)
        dom_manual_slot_unlink(element->rare_ext->manual_slot_first);
}

bool dom_slot_prepare_adoption(DomDocument* source, DomDocument* destination, DomNode* node) {
    return !dom_slot_endpoint(source, node) || dom_slot_reserve_endpoint(destination, node);
}

void dom_slot_finish_adoption(DomDocument* source, DomDocument* destination, DomNode* node, bool commit) {
    DomSlotEndpoint* old = dom_slot_endpoint(source, node);
    if (!old) return;
    if (commit) {
        dom_slot_endpoint(destination, node)->assignment = old->assignment;
        DomSlotEndpoints::erase(source->services.manual_slot_endpoints, {node});
    }
    dom_slot_end_reservation(destination, node);
}

void dom_lifecycle_release_slot_links(DomDocument* doc) {
    if (!doc || !doc->services.manual_slot_endpoints) return;
    while (hashmap_count(doc->services.manual_slot_endpoints)) {
        size_t index = 0;
        void* entry = nullptr;
        if (!hashmap_iter(doc->services.manual_slot_endpoints, &index, &entry)) break;
        DomNode* node = ((DomSlotEndpoint*)entry)->node;
        dom_slot_release_manual_links(node);
    }
    hashmap_free(doc->services.manual_slot_endpoints);
    doc->services.manual_slot_endpoints = nullptr;
}

DomSlotAssignment dom_slot_assignment(DomElement* slot) {
    DomElement* root = dom_is_html_slot(slot) ? dom_shadow_root(slot) : nullptr;
    if (!root) return {slot, nullptr, false};
    bool manual = root->shadow_style()->manual_slot_assignment;
    if (manual || dom_shadow_first_matching_slot(
            root, dom_element_attribute_value_ns(slot, "", "name")) == slot)
        return {slot, root->shadow_host_element(), manual};
    return {slot, nullptr, false};
}

DomNode* dom_slot_assigned_adjacent(const DomSlotAssignment& assignment,
                                  DomNode* current, bool forward) {
    if (!assignment.host) return nullptr;
    if (assignment.manual) {
        DomStyleRareExt* state = assignment.slot->rare_ext;
        if (!state) return nullptr;
        DomManualSlotLink* link = dom_manual_slot_link(assignment.host->doc, current);
        if (current && (!link || link->slot != assignment.slot)) return nullptr;
        link = link ? (forward ? link->next.get() : link->previous.get())
            : (forward ? state->manual_slot_first.get() : state->manual_slot_last.get());
        for (; link; link = forward ? link->next.get() : link->previous.get()) {
            if (dom_source_parent(link->node) == assignment.host) return link->node;
        }
        return nullptr;
    }
    DomNode* child = current ? dom_source_sibling(current, forward)
        : dom_source_child(assignment.host, forward);
    for (; child; child = dom_source_sibling(child, forward)) {
        if (dom_named_slot_matches(assignment.slot, child)) return child;
    }
    return nullptr;
}

DomElement* dom_find_assigned_slot(DomNode* node) {
    if (!dom_node_is_slottable(node)) return nullptr;
    DomNode* parent = dom_source_parent(node);
    DomElement* host = parent ? parent->as_element() : nullptr;
    DomElement* root = host ? host->shadow_root_element() : nullptr;
    if (!root) return nullptr;
    const ShadowStyle* state = root->shadow_style();
    if (state && state->manual_slot_assignment) {
        DomManualSlotLink* link = dom_manual_slot_link(host->doc, node);
        DomElement* slot = link ? link->slot.get() : nullptr;
        return slot && dom_shadow_root(slot) == root ? slot : nullptr;
    }
    DomElement* element = node->as_element();
    const char* name = element ? dom_element_attribute_value_ns(element, "", "slot") : nullptr;
    return dom_shadow_first_matching_slot(root, name);
}

static bool dom_slot_add_changed_root(ArrayList* roots, DomElement* root) {
    if (!root) return true;
    for (int i = 0; i < roots->length; i++) {
        if (roots->data[i] == root) return true;
    }
    return arraylist_append(roots, root);
}

bool dom_slot_set_manual_assignment(DomElement* slot, const DomManualSlotInput* inputs,
                                   int count, ArrayList* affected_roots) {
    DomStyleRareExt* state = count ? slot->ensure_rare_ext() : slot->rare_ext.get();
    if (!state) return count == 0;
    struct NodeIdentity { DomNode* node; };
    TypedHashMap<NodeIdentity, HashMapPointerMemberKeyOps<NodeIdentity, &NodeIdentity::node>> seen = {};
    if (count && !seen.init(count)) return false;

    DomManualSlotLink* first = nullptr;
    DomManualSlotLink* last = nullptr;
    bool slot_reserved = count && dom_slot_reserve_endpoint(slot->doc, slot);
    bool prepared = !count || slot_reserved;
    for (int i = 0; prepared && i < count; i++) {
        DomNode* node = inputs[i].node;
        if (seen.get({node})) continue;
        seen.set({node});
        if (seen.oom()) { prepared = false; break; }
        if (!dom_node_registry_owns(inputs[i].document, node)) { prepared = false; break; }
        DomManualSlotLink* old = dom_manual_slot_link(node->doc, node);
        if (old && old->slot != slot && dom_find_assigned_slot(node) == old->slot &&
            !dom_slot_add_changed_root(affected_roots, dom_shadow_root(old->slot))) {
            prepared = false;
            break;
        }
        DomManualSlotLink* link = (DomManualSlotLink*)mem_calloc(1, sizeof(DomManualSlotLink), MEM_CAT_DOM);
        if (!link) { prepared = false; break; }
        link->slot = lam::up(slot);
        link->node = lam::up(node);
        if (!dom_slot_reserve_endpoint(node->doc, node)) {
            mem_free(link);
            prepared = false;
            break;
        }
        link->previous = lam::up(last);
        if (last) last->next = lam::own(link);
        else first = link;
        last = link;
    }
    seen.destroy();

    // Build the ordered set before changing any existing relationships.
    if (!prepared || !dom_slot_add_changed_root(affected_roots, dom_shadow_root(slot))) {
        while (first) {
            DomManualSlotLink* next = first->next;
            dom_slot_end_reservation(first->node->doc, first->node);
            mem_free(first);
            first = next;
        }
        if (slot_reserved) dom_slot_end_reservation(slot->doc, slot);
        return false;
    }
    while (state->manual_slot_first) dom_manual_slot_unlink(state->manual_slot_first);
    for (DomManualSlotLink* link = first; link; link = link->next) {
        DomNode* node = link->node;
        dom_manual_slot_unlink(dom_manual_slot_link(node->doc, node));
        dom_slot_endpoint(node->doc, node)->assignment = link;
        dom_slot_end_reservation(node->doc, node);
    }
    state->manual_slot_first = lam::own(first);
    state->manual_slot_last = lam::up(last);
    if (slot_reserved) dom_slot_end_reservation(slot->doc, slot);
    return true;
}

static DomElement* dom_flat_node_parent(DomNode* node) {
    DomNode* source_parent = dom_source_parent(node);
    DomElement* parent = source_parent ? source_parent->as_element() : nullptr;
    if (!parent) return nullptr;
    if (parent->shadow_host_element()) return parent->shadow_host_element();
    if (parent->shadow_root_element()) return dom_find_assigned_slot(node);
    if (dom_is_html_slot(parent) && dom_slot_assigned_adjacent(dom_slot_assignment(parent))) return nullptr;
    return parent;
}

DomElement* dom_flat_tree_parent(DomElement* element) {
    return dom_flat_node_parent(element);
}

struct DomTopLayer : DomDocumentResourceData {
    lam::ArrayList<DomNodeRef> entries{MEM_CAT_DOM, 0};
};

static void dom_top_layer_destroy(DomDocumentResourceData* data) {
    DomTopLayer* layer = static_cast<DomTopLayer*>(data);
    layer->~DomTopLayer();
    mem_free(layer);
}

static DomNodeRef* dom_top_layer_entry(DomElement* element, size_t* index);

bool dom_top_layer_add(DomElement* element, DomElement* anchor) {
    if (!element || !element->doc || element->doc->destroying) return false;
    DomDocument* document = element->doc;
    DomTopLayer* layer = document->services.top_layer;
    PopoverStyle* state = element->ensure_popover_style();
    if (!state) return false;
    if (!layer) {
        void* memory = mem_alloc(sizeof(DomTopLayer), MEM_CAT_DOM);
        if (!memory) return false;
        layer = new (memory) DomTopLayer();
        if (!dom_document_add_resource(document, layer, dom_top_layer_destroy)) {
            dom_top_layer_destroy(layer);
            return false;
        }
        document->services.top_layer = layer;
    }
    size_t previous_index;
    if (dom_top_layer_entry(element, &previous_index)) {
        // a new modal show raises an entry kept alive by an open-attribute removal.
        layer->entries.remove(previous_index);
    }
    if (!layer->entries.push_back(dom_node_ref(element))) return false;
    state->in_top_layer = true;
    state->implicit_anchor = anchor && anchor->doc == document ? dom_node_ref(anchor) : DomNodeRef{};
    return true;
}

static DomNodeRef* dom_top_layer_entry(DomElement* element, size_t* index) {
    if (!element || !element->is_in_top_layer() || !element->doc) return nullptr;
    DomTopLayer* layer = element->doc->services.top_layer;
    if (!layer || element->doc->destroying) return nullptr;
    DomNodeRef ref = dom_node_ref(element);
    for (size_t i = 0; i < layer->entries.size(); i++) {
        DomNodeRef& entry = layer->entries[i];
        if (dom_node_ref_identity_compare(entry, ref) != 0) continue;
        if (index) *index = i;
        return &entry;
    }
    return nullptr;
}

void dom_top_layer_remove(DomElement* element) {
    size_t index;
    if (!dom_top_layer_entry(element, &index)) return;
    element->doc->services.top_layer->entries.remove(index);
    PopoverStyle* state = element->popover_style();
    state->in_top_layer = false;
    state->implicit_anchor = {};
}

void dom_top_layer_rebind(DomElement* previous, DomElement* replacement) {
    DomNodeRef* entry = dom_top_layer_entry(previous, nullptr);
    if (!entry || !replacement || replacement->doc != previous->doc || replacement->is_in_top_layer())
        return;
    PopoverStyle* state = replacement->ensure_popover_style();
    if (!state) return;
    PopoverStyle* previous_state = previous->popover_style();
    *entry = dom_node_ref(replacement);
    state->in_top_layer = true;
    state->implicit_anchor = previous_state->implicit_anchor;
    previous_state->in_top_layer = false;
    previous_state->implicit_anchor = {};
}

size_t dom_top_layer_count(const DomDocument* document) {
    DomTopLayer* layer = document && !document->destroying ? document->services.top_layer : nullptr;
    return layer ? layer->entries.size() : 0;
}

DomElement* dom_top_layer_at(DomDocument* document, size_t index) {
    if (index >= dom_top_layer_count(document)) return nullptr;
    DomNode* node = dom_node_ref_validate(document, document->services.top_layer->entries[index]);
    DomElement* element = node ? node->as_element() : nullptr;
    return element && element->is_in_top_layer() &&
        dom_shadow_including_contains(document->root, element) ? element : nullptr;
}

DomElement* dom_top_modal_dialog(DomDocument* document) {
    for (size_t i = dom_top_layer_count(document); i > 0; --i) {
        DomElement* element = dom_top_layer_at(document, i - 1);
        if (element && element->is_dialog_modal()) return element;
    }
    return nullptr;
}

bool dom_node_is_inert(DomNode* node) {
    if (!node) return false;
    DomDocument* document = dom_node_ancestor_document(node);
    DomElement* modal = dom_top_modal_dialog(document);
    DomElement* element = node->as_element();
    if (!element) element = dom_flat_node_parent(node);
    // inert follows flat-tree ancestry, including assigned slots and shadow hosts.
    for (; element; element = dom_flat_tree_parent(element)) {
        // the attribute is the cheap filter; the namespace walk runs only when it is present.
        if (element->get_attribute("inert") &&
            !strcmp(dom_element_namespace_uri(element), "http://www.w3.org/1999/xhtml")) return true;
        // the topmost modal escapes inherited inertness at its own boundary.
        if (element == modal) { modal = nullptr; break; }
    }
    if (modal && dom_shadow_including_contains(document->root, node)) return true;
    DomNode* frame = document && document->embedding_document
        ? dom_node_ref_validate(document->embedding_document, document->embedding_element_ref) : nullptr;
    return frame && dom_node_is_inert(frame);
}

CssEnum dom_html_direction_state(DomElement* element) {
    if (!element) return CSS_VALUE__UNDEF;
    // most elements carry no dir attribute; test it before the namespace walk.
    const char* value = dom_element_attribute_value_ns(element, "", "dir");
    if (!value || strcmp(dom_element_namespace_uri(element), "http://www.w3.org/1999/xhtml"))
        return CSS_VALUE__UNDEF;
    if (str_ieq_cstr(value, "ltr")) return CSS_VALUE_LTR;
    if (str_ieq_cstr(value, "rtl")) return CSS_VALUE_RTL;
    return str_ieq_cstr(value, "auto") ? CSS_VALUE_AUTO : CSS_VALUE__UNDEF;
}

bool dom_element_has_directionality_hint(DomElement* element) {
    // each test below requires the HTML namespace itself, so none walks it for other elements.
    return dom_html_direction_state(element) != CSS_VALUE__UNDEF ||
        dom_element_is_html_tag(element, MARKUP_NAME_BDI) ||
        (dom_element_is_html_tag(element, MARKUP_NAME_INPUT) &&
         form_input_kind(dom_element_attribute_value_ns(element, "", "type")) == FORM_INPUT_KIND_TEL);
}

int dom_find_strong_direction(DomNode* node, bool skip_explicit_dir,
        bool first, bool raw_content, DomDirectionValueResolver resolve_value, void* context) {
    int last_strong = 0;
    // walk source descendants without one native stack frame per DOM level.
    for (DomNode* current = node; current;) {
        DomElement* element = current->as_element();
        bool excluded = false;
        int strong = 0;
        if (current->is_text()) {
            DomText* text = current->as_text();
            if (text->text && text->length)
                strong = utf8_bidi_strong_direction(text->text, text->length, first);
        } else if (element) {
            NameId html_tag = dom_element_html_tag(element);
            excluded = ((raw_content || skip_explicit_dir) && element->is_synthetic()) ||
                (!raw_content && ((html_tag == MARKUP_NAME_SCRIPT || html_tag == MARKUP_NAME_STYLE ||
                    html_tag == MARKUP_NAME_TEXTAREA) ||
                    (element->tag_name() && strcmp(element->tag_name(), "::marker") == 0) ||
                    (skip_explicit_dir && (dom_html_direction_state(element) != CSS_VALUE__UNDEF ||
                        html_tag == MARKUP_NAME_BDI))));
            if (!excluded && !raw_content && skip_explicit_dir && dom_is_html_slot(element)) {
                DomElement* root = dom_shadow_root(element);
                // HTML contained-text auto direction treats a shadow slot as its host's direction.
                if (root) {
                    strong = dom_element_directionality(root->shadow_host_element(), resolve_value, context);
                    excluded = true;
                }
            }
        }
        if (strong) {
            if (first) return strong;
            last_strong = strong;
        }
        current = element && !excluded && element->first_child ? element->first_child :
            dom_next_after_subtree(node, current);
    }
    return last_strong;
}

int dom_element_directionality(DomElement* element,
        DomDirectionValueResolver resolve_value, void* context) {
    for (DomElement* current = element; current; current = dom_parent_element(current)) {
        CssEnum state = dom_html_direction_state(current);
        if (state == CSS_VALUE_LTR) return -1;
        if (state == CSS_VALUE_RTL) return 1;
        NameId html_tag = dom_element_html_tag(current);
        bool input = html_tag == MARKUP_NAME_INPUT;
        bool textarea = html_tag == MARKUP_NAME_TEXTAREA;
        bool bdi = html_tag == MARKUP_NAME_BDI;
        if (state == CSS_VALUE_AUTO || bdi) {
            bool control = textarea || (input && html_input_has_auto_direction_value(dom_element_attribute_value_ns(current, "", "type")));
            const char* value = control && resolve_value ? resolve_value(current, context) : nullptr;
            if (!value && control && input) {
                value = dom_element_attribute_value_ns(current, "", "value");
                if (!value) value = ""; // void input descendants never contribute to its value.
            }
            if (value) return utf8_bidi_strong_direction(value, strlen(value), true) > 0 ? 1 : -1;
            DomSlotAssignment assignment = dom_slot_assignment(current);
            DomNode* assigned = dom_slot_assigned_adjacent(assignment);
            for (DomNode* child = assigned; child; child = dom_slot_assigned_adjacent(assignment, child)) {
                int strong = dom_find_strong_direction(child, true, true, false, resolve_value, context);
                if (strong) return strong;
            }
            // a nonempty neutral assignment suppresses fallback content as well.
            if (assigned) return -1;
            // raw textarea value includes every text descendant; isolated subtrees are excluded elsewhere.
            for (DomNode* child = current->first_child; child; child = child->next_sibling) {
                int strong = dom_find_strong_direction(child, !control, true, control, resolve_value, context);
                if (strong) return strong;
            }
            return -1;
        }
        // telephone controls default to LTR even when their parent is RTL.
        if (input && form_input_kind(dom_element_attribute_value_ns(current, "", "type")) == FORM_INPUT_KIND_TEL) return -1;
    }
    return -1;
}

static void dom_option_collect_normalized_text(DomNode* node, StrBuf* out,
                                                bool* previous_whitespace) {
    if (!node || !out || !previous_whitespace) return;
    if (node->is_text()) {
        DomText* text = node->as_text();
        if (!text || !text->text) return;
        *previous_whitespace = strbuf_append_collapsed_ascii_whitespace(
            out, text->text, text->length, true, *previous_whitespace);
        return;
    }
    if (!node->is_element()) return;
    DomElement* element = node->as_element();
    // The option label's HTML-aware text excludes script contents.
    if (element->tag() == MARKUP_NAME_SCRIPT) return;
    for (DomNode* child = element->first_child; child; child = child->next_sibling) {
        dom_option_collect_normalized_text(child, out, previous_whitespace);
    }
}

void dom_option_text_normalized(DomElement* option, StrBuf* out) {
    if (!option || option->tag() != MARKUP_NAME_OPTION || !out) return;
    bool previous_whitespace = true;
    dom_option_collect_normalized_text(option, out, &previous_whitespace);
    while (out->length > 0 && out->str[out->length - 1] == ' ') {
        out->str[--out->length] = '\0';
    }
}

// Runtime-cleanup hook: the full runtime layer (lambda/runner.cpp's
// runtime_init) installs this so the input/css layer doesn't hard-depend on
// runner.cpp's runtime_cleanup. NULL in input-only unit-test builds — safe
// because those builds never create a document->lambda_runtime.
static void (*g_runtime_cleanup_hook)(Runtime*) = nullptr;
extern "C" void dom_set_runtime_cleanup_hook(void (*fn)(Runtime*)) {
    g_runtime_cleanup_hook = fn;
}

// Timing accumulators for cascade profiling
static thread_local int64_t g_apply_decl_count = 0;

void reset_dom_element_timing() {
    g_apply_decl_count = 0;
}

void log_dom_element_timing() {
#ifndef LAMBDA_NO_CONSOLE_DUMP
    log_info("[TIMING] cascade detail: decl_count: %lld", g_apply_decl_count);
#endif
}

// Forward declaration
DomElement* build_dom_tree_from_element(Element* elem, DomDocument* document, DomElement* parent);
DomElement* build_dom_tree_from_element_with_input(Element* elem, DomDocument* document, DomElement* parent);
const char* extract_element_attribute(Element* elem, const char* attr_name, Arena* arena);

static DomText* dom_text_from_fat_string(DomDocument* doc, String* string_value) {
    if (!doc || !string_value) return nullptr;
    if (!dom_document_owns_node_storage(doc, string_value)) return nullptr;

    DomText* candidate = string_to_dom_text(string_value);
    if (!dom_document_owns_node_storage(doc, candidate)) return nullptr;
    if (candidate->node_type != DOM_NODE_TEXT || (candidate->doc && candidate->doc != doc)) return nullptr;
    if (candidate->native_string != string_value) return nullptr;
    // Every adopted fat string needs a live identity, including strings
    // flattened from arrays and text introduced by MarkEditor mutations.
    if (!candidate->id) candidate->id = dom_document_alloc_node_id(doc);
    size_t primary_size = sizeof(DomText) + sizeof(String) + candidate->length + 1;
    if (!dom_node_registry_register(doc, candidate, primary_size, true)) return nullptr;
    return candidate;
}

DomText* dom_find_text_child(DomElement* parent, String* string_value) {
    if (!parent || !string_value) return nullptr;
    for (DomNode* child = parent->first_child; child; child = child->next_sibling) {
        if (!child->is_text()) continue;
        DomText* text = child->as_text();
        if (text && text->native_string == string_value) return text;
    }
    return nullptr;
}

static String* dom_create_mutation_string(MarkBuilder* builder, StrView content, bool use_dom_text_string) {
    if (!builder || !content.str) return nullptr;
    return use_dom_text_string ? builder->createDomTextString(content.str, content.length)
        : builder->createString(content.str, content.length);
}

// ============================================================================
// DOM Document Creation and Destruction
// ============================================================================

DomDocument* dom_document_create(Input* input) {
    // Allocate document structure
    DomDocument* document = (DomDocument*)mem_calloc(1, sizeof(DomDocument), MEM_CAT_INPUT_CSS);
    if (!document) {
        log_error("dom_document_create: failed to allocate document");
        return nullptr;
    }

    if (!document->init(input)) {
        mem_free(document);
        return nullptr;
    }
    document->owns_input_resources = true;

    log_debug("dom_document_create: created document with arena");
    return document;
}

bool DomDocument::init(Input* source_input) {
    if (!source_input) {
        log_error("dom_document_create: input is required");
        return false;
    }

    if (source_input->name_pool) {
        String* html_uri = namespace_uri_intern(source_input->name_pool, HTML_NAMESPACE_URI);
        String* empty_uri = namespace_uri_intern(source_input->name_pool, "");
        if (!html_uri || !empty_uri) return false;
        services.html_namespace_uri = lam::up((const char*)html_uri->chars);
        services.empty_namespace_uri = lam::up((const char*)empty_uri->chars);
    }

    // Reuse the input's per-document memory sub-context so the DOM pool/arena are
    // attributed to the same document (URL) as the parsed source. The whole
    // document subtree is reclaimed together at free_document() time.
    MemContext* dctx = source_input->mem_ctx ? (MemContext*)source_input->mem_ctx : NULL;
    services.mem_ctx = dctx;

    // Keep selectively released document records separate from the node region.
    document_pool = lam::own(mem_pool_create_sized_aligned(
        dctx, 0, POOL_ALIGNMENT_8, MEM_ROLE_NODE, "dom.document.pool"));
    if (!document_pool) {
        log_error("dom_document_create: failed to create pool");
        return false;
    }

    if (!dom_lifecycle_init(this)) {
        log_error("dom_document_create: failed to create node lifecycle registry");
        destroy();
        return false;
    }

    if (!style_epoch_manager_init(this)) {
        log_error("dom_document_create: failed to create style epoch manager");
        destroy();
        return false;
    }

    // Create arena for all DOM node allocations
    node_arena = lam::own(mem_arena_create(dctx, MEM_ROLE_NODE, "dom.node.arena"));
    if (!node_arena) {
        log_error("dom_document_create: failed to create arena");
        // Factory-created DOM roots must unregister their memory-context nodes on teardown.
        destroy();
        return false;
    }

    input = source_input;
    root = nullptr;
    // Factory allocation uses mem_calloc, so DomJsRuntime's constructor is bypassed.
    js.implicit_doctype = true;
    js.mutation_records = js.inline_mutation_records;
    js.mutation_record_capacity = DOM_JS_MUTATION_RECORD_CAP;
    return true;
}

void dom_document_destroy(DomDocument* document) {
    if (!document) {
        return;
    }
    document->destroy();
    mem_free(document);
}

Input* dom_document_take_owned_input_resources(DomDocument* document) {
    if (!document || !document->owns_input_resources) return nullptr;
    document->owns_input_resources = false;
    return document->input;
}

void dom_document_borrow_input_resources(DomDocument* document) {
    if (document) document->owns_input_resources = false;
}

bool dom_document_finalize_loader_pool(DomDocument* document, Pool* pool) {
    if (!document || !pool) return false;
    if (!document->owned_loader_pool) {
        document->owned_loader_pool = lam::own(pool);
        return true;
    }
    if (document->owned_loader_pool != pool) {
        // A loader such as a Lambda document can replace itself with a fresh
        // HTML document. Its original pool then has no surviving consumers.
        mem_pool_destroy(pool);
    }
    return true;
}

bool dom_document_replace_url(DomDocument* document, Url* replacement) {
    if (!document || !replacement) return false;
    if (!document->url) {
        document->url = lam::own(replacement);
        return true;
    }
    return url_replace_contents(document->url, replacement);
}

static Url* dom_document_resource_base(const DomDocument* document) {
    if (!document) return nullptr;
    DomNode* root = (DomNode*)document->root;
    DomNode* node = root;
    while (node) {
        DomElement* element = node->is_element() ? node->as_element() : nullptr;
        bool html = element && !strcmp(dom_element_namespace_uri(element), "http://www.w3.org/1999/xhtml");
        if (html && !strcmp(element->tag_name(), "base")) {
            const char* href = element->get_attribute("href");
            if (href) {
                Url* resolved = document->url ? url_parse_with_base(href, document->url) : url_parse(href);
                if (resolved && url_is_valid(resolved) && resolved->scheme != URL_SCHEME_DATA &&
                        resolved->scheme != URL_SCHEME_JAVASCRIPT) return resolved;
                if (resolved) url_destroy(resolved);
                // the first base with href owns resolution, including invalid values.
                break;
            }
        }
        // template contents are inert and cannot supply the document resource base.
        DomNode* child = element && !(html && !strcmp(element->tag_name(), "template"))
            ? dom_source_child(element, true) : nullptr;
        if (child) { node = child; continue; }
        while (node && node != root && !dom_source_sibling(node, true)) node = dom_source_parent(node);
        node = node && node != root ? dom_source_sibling(node, true) : nullptr;
    }
    return document->url ? url_clone(document->url) : url_parse("about:blank");
}

Url* dom_document_resolve_url(DomDocument* document) {
    return dom_document_resource_base(document);
}

Url* dom_document_resolve_url(const DomDocument* document, const char* reference) {
    if (!document && reference) return url_parse_with_base(reference, nullptr);
    Url* base = document ? dom_document_resource_base(document) : url_parse("about:blank");
    if (!reference) return base;
    Url* result = url_parse_with_base(reference, base);
    if (base) url_destroy(base);
    return result;
}

extern "C" __attribute__((weak)) void dom_css_document_language_changed(void* document) {
    DomDocument* doc = (DomDocument*)document;
    if (doc) { doc->advance_mutation_epoch(); doc->style_content_epoch++; }
}

static bool dom_document_replace_language(DomDocument* document, lam::Own<char>* slot, StrView value) {
    if (!document || !slot) return false;
    if ((!*slot && !value.length) || (*slot && str_eq(*slot, strlen(*slot), value.str, value.length)))
        return true;
    char* replacement = value.length ? mem_dup_n(value.str, value.length, MEM_CAT_DOM) : nullptr;
    if (value.length && !replacement) return false;
    lam::free_owned(*slot);
    *slot = lam::own(replacement);
    dom_css_document_language_changed(document);
    return true;
}

const char* dom_document_default_language(const DomDocument* document) {
    if (!document) return nullptr;
    return document->services.pragma_language ? document->services.pragma_language :
        document->services.protocol_language;
}

bool dom_document_set_content_language(DomDocument* document, const char* header) {
    if (!document) return false;
    StrView value = {nullptr, 0};
    // HTTP lists describe an audience; only one language is a node-language fallback.
    if (header && !strchr(header, ',')) {
        const char* end = header + strlen(header);
        while (header < end && str_char_is_ascii_space(*header)) header++;
        while (end > header && str_char_is_ascii_space(end[-1])) end--;
        value = {header, (size_t)(end - header)};
    }
    return dom_document_replace_language(document, &document->services.protocol_language, value);
}

bool dom_document_process_metadata_insertion(DomDocument* document, DomNode* subtree) {
    if (!document || document->xml_document || !subtree || !subtree->is_element() ||
        subtree->as_element()->doc != document ||
        !dom_element_is_connected(subtree->as_element())) return false;
    StrView candidate = {nullptr, 0};
    for (DomNode* node = subtree; node;) {
        DomElement* element = node->as_element();
        if (dom_element_is_html_tag(element, MARKUP_NAME_META)) {
            const char* equiv = dom_element_attribute_value_ns(element, "", "http-equiv");
            const char* content = dom_element_attribute_value_ns(element, "", "content");
            if (equiv && str_ieq_cstr(equiv, "content-language") && content && !strchr(content, ',')) {
                while (*content && str_char_is_ascii_space(*content)) content++;
                const char* end = content;
                while (*end && !str_char_is_ascii_space(*end)) end++;
                if (end != content) candidate = {content, (size_t)(end - content)};
            }
        }
        // parser-backed template contents are inert until their detached fragment is materialized.
        bool inert_template = dom_element_is_html_tag(element, MARKUP_NAME_TEMPLATE);
        node = element && !inert_template && element->first_child ? element->first_child :
            dom_next_after_subtree(subtree, node);
    }
    // an unsuccessful pragma and later removal never erase a successfully processed default.
    return candidate.length && dom_document_replace_language(document,
        &document->services.pragma_language, candidate);
}

const char* dom_element_language(DomElement* element) {
    if (!element) return nullptr;
    for (DomElement* current = element; current;) {
        const char* language = dom_element_attribute_value_ns(current,
            "http://www.w3.org/XML/1998/namespace", "lang");
        const char* namespace_uri = dom_element_namespace_uri(current);
        bool html = strcmp(namespace_uri, "http://www.w3.org/1999/xhtml") == 0;
        if (!language && (html || strcmp(namespace_uri, "http://www.w3.org/2000/svg") == 0))
            language = dom_element_attribute_value_ns(current, "", "lang");
        if (language) return language;
        current = dom_parent_element(current);
    }
    return dom_document_default_language(element->doc);
}

static void dom_document_destroy_resource(lam::Own<DomDocumentResource>* link) {
    DomDocumentResource* resource = *link;
    *link = resource->next;
    if (resource->destroy) resource->destroy(resource->data);
    mem_free(resource);
}

void DomDocument::destroy() {
    destroying = true;
    dom_retire_begin_destroy(this);
    mem_free(services.preferred_languages); services.preferred_languages = nullptr;
    lam::free_owned(services.pragma_language);
    lam::free_owned(services.protocol_language);
    float ext_rate = services.element_count
        ? 100.0f * (float)services.ext_allocations / (float)services.element_count
        : 0.0f;
    float cache_rate = services.element_count
        ? 100.0f * (float)services.layout_cache_allocations / (float)services.element_count
        : 0.0f;
    log_debug("DOM_PROP_ALLOCATION_RATE elements=%u ext=%u ext_rate=%.1f%% layout_cache=%u cache_rate=%.1f%%",
              services.element_count, services.ext_allocations, ext_rate,
              services.layout_cache_allocations, cache_rate);
    if (html_root) {
        svg_unregister_image_resolvers_for_tree(html_root);
    }

    dom_document_clear_embedding(this);

    if (pending_navigation_url) {
        mem_free(pending_navigation_url);
        pending_navigation_url = nullptr;
    }
    if (behavior_init_controls) {
        arraylist_free(behavior_init_controls);
        behavior_init_controls = nullptr;
    }

    // release journal holds before an adopted document resource can destroy its physical nodes.
    dom_js_mutation_records_destroy(this);
    form_control_release_document(this, true);

    // adopted-document resources can destroy the arenas still named by slot links.
    dom_lifecycle_release_slot_links(this);
    dom_lifecycle_release_backing_roots(this);
    // Runtime-backed extension values must release their GC roots while the
    // document's retained Lambda runtime is still alive.
    while (resources) dom_document_destroy_resource(&resources);

    if (lambda_runtime) {
        if (g_runtime_cleanup_hook) g_runtime_cleanup_hook(lambda_runtime);
        mem_free(lambda_runtime);
        lambda_runtime = nullptr;
    }

    // Canonical styles use independent pools and must disappear while the
    // document pool that owns their manager/list is still valid.
    style_epoch_manager_destroy(this);

    // The lifecycle registry owns detached-candidate metadata backed by the
    // document pool, so tear it down before its registered node arena.
    dom_lifecycle_destroy(this);

    // Incremental Lambda reconciliation maps backing Elements to DOM wrappers
    // with heap storage outside the document pool.
    if (element_dom_map) {
        hashmap_free(element_dom_map);
        element_dom_map = nullptr;
    }
    if (services.tag_name_overrides) {
        hashmap_free(services.tag_name_overrides);
        services.tag_name_overrides = nullptr;
    }

    // Note: root and all DOM nodes are allocated from arena,
    // so they will be freed when arena is destroyed
    if (node_arena) {
        // Factory-created DOM roots must unregister their memory-context nodes on teardown.
        mem_arena_destroy(node_arena);
        node_arena = nullptr;
    }

    if (document_pool) {
        mem_pool_destroy(document_pool);
        document_pool = nullptr;
    }

    // Note: Input* is not owned by document, don't free it
    log_debug("dom_document_destroy: destroyed document and arena");
}

bool dom_document_add_resource(DomDocument* document, DomDocumentResourceData* data,
                               DomDocumentResourceDestroyFn destroy, Context* runtime_owner,
                               DomDocumentResourceDestroyFn retire_runtime) {
    if (!document || !data || !destroy) return false;
    DomDocumentResource* resource = (DomDocumentResource*)mem_calloc(
        1, sizeof(DomDocumentResource), MEM_CAT_LAYOUT);
    if (!resource) return false;
    resource->data = lam::own(data);
    resource->destroy = destroy;
    resource->runtime_owner = lam::up(runtime_owner);
    resource->retire_runtime = retire_runtime;
    resource->next = document->resources;
    document->resources = lam::own(resource);
    return true;
}

bool dom_document_set_resource_pending_work(DomDocument* document, DomDocumentResourceData* data,
    bool (*pending)(DomDocumentResourceData*)) {
    if (!document) return false;
    for (DomDocumentResource* resource=document->resources;resource;resource=resource->next) {
        if (resource->data==data) { resource->pending_work=pending; return true; }
    }
    return false;
}

bool dom_document_has_pending_work(DomDocument* document) {
    if (!document) return false;
    bool pending = false;
    for (DomDocumentResource* resource=document->resources;resource;resource=resource->next)
        // polling also delivers completions; one slow resource must not starve its siblings.
        if (resource->pending_work && resource->pending_work(resource->data)) pending = true;
    return pending;
}

bool dom_document_release_resource(DomDocument* document, DomDocumentResourceData* data) {
    if (!document || !data) return false;
    lam::Own<DomDocumentResource>* link = &document->resources;
    while (*link) {
        DomDocumentResource* resource = *link;
        if (resource->data == data) {
            dom_document_destroy_resource(link);
            return true;
        }
        link = &resource->next;
    }
    return false;
}

bool dom_document_bind_resource_runtime(DomDocument* document, DomDocumentResourceData* data,
        Context* runtime_owner, DomDocumentResourceDestroyFn retire_runtime) {
    if (!document || !data || !runtime_owner) return false;
    for (DomDocumentResource* resource = document->resources; resource; resource = resource->next) {
        if (resource->data != data) continue;
        if (resource->runtime_owner && resource->runtime_owner != runtime_owner) return false;
        resource->runtime_owner = lam::up(runtime_owner);
        resource->retire_runtime = retire_runtime;
        return true;
    }
    return false;
}

void dom_document_release_runtime_resources(DomDocument* document, Context* runtime_owner) {
    if (!document || !runtime_owner) return;
    lam::Own<DomDocumentResource>* link = &document->resources;
    while (*link) {
        DomDocumentResource* resource = *link;
        if (resource->runtime_owner == runtime_owner) {
            if (!resource->retire_runtime) { dom_document_destroy_resource(link); continue; }
            // clear the binding before callbacks so repeated retirement cannot unroot twice.
            resource->runtime_owner = nullptr;
            resource->retire_runtime(resource->data);
        }
        link = &resource->next;
    }
}

static DomDocument* dom_document_storage_parent(DomDocument* frame) {
    return frame->embedding_document ? frame->embedding_document.get() : frame->retired_frame_owner.get();
}

static void dom_document_add_foreign_wrappers(DomDocument* frame, size_t count) {
    for (; frame; frame = dom_document_storage_parent(frame)) {
        frame->embedded_foreign_wrappers += count;
    }
}

static void dom_document_subtract_foreign_wrappers(DomDocument* frame, size_t count) {
    for (; frame; frame = dom_document_storage_parent(frame)) {
        frame->embedded_foreign_wrappers -= count;
        if (!frame->embedded_foreign_wrappers && frame->retired_frame_owner) {
            frame->retired_frame_owner->retired_frame_cleanup_pending = true;
        }
    }
}

void dom_document_retain_foreign_wrapper(DomDocument* document) {
    dom_document_add_foreign_wrappers(document, 1);
}

void dom_document_release_foreign_wrapper(DomDocument* document) {
    dom_document_subtract_foreign_wrappers(document, 1);
}

bool dom_document_set_embedding(DomDocument* embedded, DomDocument* parent,
                                DomElement* iframe) {
    if (!embedded || !parent || !iframe || iframe->doc != parent) return false;
    DomNodeRef ref = dom_node_ref((DomNode*)iframe);
    if (!dom_node_ref_validate(parent, ref) ||
        !dom_node_pin(parent, ref, DOM_NODE_PIN_EXTERNAL)) {
        return false;
    }
    dom_document_clear_embedding(embedded);
    embedded->embedding_document = lam::up(parent);
    embedded->embedding_element_ref = ref;
    dom_document_add_foreign_wrappers(parent, embedded->embedded_foreign_wrappers);
    parent->embedded_evaluator_pending = true;
    return true;
}

void dom_document_clear_embedding(DomDocument* embedded) {
    if (!embedded) return;
    if (embedded->embedding_document &&
        embedded->embedding_element_ref.address) {
        dom_node_unpin(embedded->embedding_document,
                       embedded->embedding_element_ref,
                       DOM_NODE_PIN_EXTERNAL);
    }
    if (embedded->embedded_foreign_wrappers) {
        dom_document_subtract_foreign_wrappers(dom_document_storage_parent(embedded),
            embedded->embedded_foreign_wrappers);
    }
    embedded->embedding_document = nullptr;
    embedded->embedding_element_ref = {nullptr, 0};
    embedded->retired_frame_owner = nullptr;
}

void dom_document_retire_embedding(DomDocument* embedded, DomDocument* owner) {
    // The parent's resource keeps the ancestry alive after its iframe pin leaves.
    dom_document_clear_embedding(embedded);
    embedded->retired_frame_owner = lam::up(owner);
    dom_document_add_foreign_wrappers(owner, embedded->embedded_foreign_wrappers);
}

void dom_document_preserve_embedded_storage(DomDocument* document) {
    // An outer owner of a nested frame can also outlive its embedding ancestors.
    for (auto* frame = document; frame; frame = dom_document_storage_parent(frame)) {
        frame->embedded_storage_exposed = true;
    }
}

DomElement* dom_document_embedding_element(DomDocument* embedded) {
    if (!embedded || !embedded->embedding_document) return nullptr;
    DomNode* node = dom_node_ref_validate(embedded->embedding_document,
                                          embedded->embedding_element_ref);
    return node && node->is_element() ? node->as_element() : nullptr;
}

// ============================================================================
// DOM Element Creation and Destruction
// ============================================================================

uint32_t dom_document_alloc_node_id(DomDocument* doc) {
    if (!doc) return 0;
    if (!doc->next_node_id) doc->next_node_id = 1; // C-allocated documents start zeroed
    if (doc->next_node_id == UINT32_MAX) {
        // an issued handle can survive a detached node; a document must never repeat an identity.
        log_error("dom_node_identity: document exhausted its node ids");
        abort();
    }
    return doc->next_node_id++;
}

static void dom_element_release_cached_id(DomElement* element) {
    if (!element || !element->id) return;
    if (element->doc && element->storage_pool()) {
        pool_free(element->storage_pool(), (void*)element->id);
    }
    dom_element_clear_id(element);
}

DomClassList* DomClassList::allocate(Pool* pool, int capacity) {
    size_t bytes;
    if (capacity <= 0 ||
        !lam::checked_mul_add(capacity, sizeof(const char*), sizeof(DomClassList), &bytes)) {
        return nullptr;
    }
    return (DomClassList*)pool_calloc(pool, bytes);
}

static int dom_class_list_index(const DomClassList* classes, StrView name) {
    if (!classes) return -1;
    for (int i = 0; i < classes->class_count; i++) {
        if (strview_equal(&name, classes->class_names[i])) return i;
    }
    return -1;
}

static StrView dom_next_class_token(const char*& cursor, const char* end) {
    auto space = [](char byte) { return str_is_html_space(byte) && byte != '\f'; };
    while (cursor < end && space(*cursor)) cursor++;
    const char* start = cursor;
    while (cursor < end && !space(*cursor)) cursor++;
    return {start, (size_t)(cursor - start)};
}

bool dom_class_attribute_has_token(const char* value, const char* name, bool case_sensitive) {
    return value && dom_class_attribute_has_token(strview_from_cstr(value), name, case_sensitive);
}

bool dom_class_attribute_has_token(StrView value, const char* name, bool case_sensitive) {
    if (!value.str || !name) return false;
    const size_t length = strlen(name);
    const char* cursor = value.str;
    const char* end = cursor + value.length;
    for (StrView token = dom_next_class_token(cursor, end); token.length;
         token = dom_next_class_token(cursor, end)) {
        if (case_sensitive ? str_eq(token.str, token.length, name, length) :
            str_icmp(token.str, token.length, name, length) == 0) return true;
    }
    return false;
}

static DomClassList* dom_parse_class_list(Pool* pool, StrView value, bool unique) {
    if (!value.str) return nullptr;

    // use the same token boundaries for sizing and filling the trailing array.
    int capacity = 0;
    const char* cursor = value.str;
    const char* end = cursor + value.length;
    while (dom_next_class_token(cursor, end).length) {
        if (capacity == INT_MAX) return nullptr;
        capacity++;
    }
    DomClassList* classes = DomClassList::allocate(pool, capacity);
    if (!classes) return nullptr;

    cursor = value.str;
    for (StrView token = dom_next_class_token(cursor, end); token.length;
         token = dom_next_class_token(cursor, end)) {
        // CSS selector spelling cannot match a NUL. Keep the raw token in the attribute.
        if (memchr(token.str, 0, token.length)) continue;
        if (unique && dom_class_list_index(classes, token) >= 0) continue;
        const char* copy = pool_dup_n(pool, token.str, token.length);
        if (copy) classes->class_names[classes->class_count++] = copy;
    }
    if (!classes->class_count) {
        pool_free(pool, classes);
        return nullptr;
    }
    if (classes->class_count < capacity) {
        // duplicates can leave unused slots after an attribute edit.
        size_t bytes = sizeof(DomClassList) + classes->class_count * sizeof(const char*);
        DomClassList* compact = (DomClassList*)pool_realloc(pool, classes, bytes);
        if (compact) return compact;
    }
    return classes;
}

static void dom_element_release_cached_classes(DomElement* element) {
    if (!element || !element->classes) return;
    Pool* pool = element->storage_pool();
    if (element->doc && pool) {
        for (int i = 0; i < element->class_count(); i++) {
            pool_free(pool, (void*)element->classes->class_names[i]);
        }
        lam::free_owned(pool, element->classes);
    } else {
        element->classes = nullptr;
    }
}

DomElement* DomElement::create_in(Arena* arena) {
    if (!arena) return nullptr;
    // Arena zeroing is the construction contract; only the discriminator is non-zero.
    DomElement* element = (DomElement*)arena_calloc(arena, sizeof(DomElement));
    if (element) element->node_type = DOM_NODE_ELEMENT;
    return element;
}

DomElement* DomElement::create_in(Pool* pool) {
    if (!pool) return nullptr;
    DomElement* element = (DomElement*)pool_calloc(pool, sizeof(DomElement));
    if (element) {
        element->node_type = DOM_NODE_ELEMENT;
        // View-pool generated boxes have no Lambda backing; zero flags would
        // otherwise make their embedded placeholder look tree-owned.
        element->set_synthetic(true);
    }
    return element;
}

DomElement* DomElement::create(DomDocument* doc, const char* tag_name,
                               Element* native_element) {
    if (!doc || !doc->node_arena || !tag_name) return nullptr;
    return create_in(create_in(doc->node_arena), doc, tag_name, native_element);
}

struct DomTagNameOverride {
    const DomElement* element;
    const char* name;
};

using DomTagNameOverrides = TypedHashMap<DomTagNameOverride,
    HashMapPointerMemberKeyOps<DomTagNameOverride, &DomTagNameOverride::element>>;

static StrView dom_backing_tag_name(const DomElement* element) {
    const auto* type = static_cast<const TypeMap*>(element->elmt.type);
    if (element->is_synthetic() || !typemap_has_element_layout(type)) return {};
    return static_cast<const TypeElmt*>(type)->name;
}

static void dom_clear_tag_name_override(DomElement* element) {
    if (!element->flag(ELMT_FLAG_TAG_NAME_NONCANONICAL)) return;
    DomDocument* owner = element->storage_owner();
    if (owner) DomTagNameOverrides::erase(owner->services.tag_name_overrides, {element, nullptr});
}

const char* DomElement::noncanonical_tag_name() const {
    if (const DomDocument* owner = storage_owner()) {
        if (const auto* entry = DomTagNameOverrides::get(
                owner->services.tag_name_overrides, {this, nullptr})) {
            return entry->name;
        }
    }
    return dom_backing_tag_name(this).str;
}

static bool dom_set_tag_name(DomElement* element, const char* spelling, NameId id) {
    StrView canonical = well_known_name_view(id);
    bool noncanonical = !canonical.str || strcmp(canonical.str, spelling) != 0;
    StrView backing = noncanonical ? dom_backing_tag_name(element) : StrView{};
    if (noncanonical && (!backing.str || !strview_equal(&backing, spelling))) {
        // keep assembled QNames and caller-supplied aliases with the physical owner (D5.5.1).
        DomDocument* owner = element->storage_owner();
        NamePool* names = dom_name_pool(owner);
        String* interned = names ? name_pool_create_name(names, spelling) : nullptr;
        if (!interned) return false;
        auto& overrides = owner->services.tag_name_overrides;
        if (!overrides) overrides = lam::own(DomTagNameOverrides::create(0));
        if (!overrides) return false;
        DomTagNameOverrides::set(overrides, {element, interned->chars});
        if (DomTagNameOverrides::oom(overrides)) return false;
    } else {
        dom_clear_tag_name_override(element);
    }
    element->set_flag(ELMT_FLAG_TAG_NAME_NONCANONICAL, noncanonical);
    element->tag_id = id;
    return true;
}

static bool dom_snapshot_backing(DomDocument* doc, Element* snapshot, Element* source) {
    if (!elmt_clone_type_for_mutation(snapshot, doc->input->pool, true)) return false;
    if (snapshot->data_cap > 0) {
        snapshot->data = pool_alloc(doc->input->pool, snapshot->data_cap);
        if (!snapshot->data) return false;
        memcpy(snapshot->data, source->data, snapshot->data_cap);
    }
    if (snapshot->capacity > 0) {
        snapshot->items = (Item*)arena_alloc(doc->input->arena,
            (size_t)snapshot->capacity * sizeof(Item));
        if (!snapshot->items) return false;
        memcpy(snapshot->items, source->items, (size_t)snapshot->capacity * sizeof(Item));
    }
    snapshot->cow_state = 0;
    return true;
}

DomElement* DomElement::create_in(DomElement* element, DomDocument* doc,
                                  const char* tag_name, Element* native_element) {
    if (!element || !doc || !tag_name) return nullptr;

    bool reinitializing = element->doc != nullptr;
    if (reinitializing && element->doc != doc && !element->preserve_storage_owner())
        return nullptr;
    uint32_t retained_id = reinitializing && element->doc == doc
        ? static_cast<DomNode*>(element)->id : 0;
    if (reinitializing) {
        // UI rebuilds reuse fat Lambda-element storage; stale tree links and
        // attribute caches would splice the previous DOM epoch into the new one.
        dom_unlink_from_sibling_chain(element);
        for (DomNode* child = element->first_child; child;) {
            DomNode* next = child->next_sibling;
            if (child->parent == element) {
                dom_unlink_from_sibling_chain(child);
                dom_node_schedule_detached(element->doc, child);
            }
            child = next;
        }
        element->first_child = nullptr;
        element->last_child = nullptr;
        dom_element_release_cached_id(element);
        dom_element_release_cached_classes(element);
        dom_element_clear_synthetic_attributes(element);
        clear_direct_namespace_uri(element);
        element->shared_pseudo_reset_slots = 0;
        element->set_flag(ELMT_FLAG_LOCAL_NAME_IS_TAG, false);
        element->set_flag(ELMT_FLAG_LOCAL_NAME_IS_TAG_SUFFIX, false);
        if (element->rare_ext) element->rare_ext->name_id = NAME_ID_NONE;
        if (element->specified_style_shared()) {
            style_epoch_unbind_element(element);
        } else if (element->specified_style_borrowed()) {
            style_tree_release_borrow(element->specified_style);
            element->specified_style = nullptr;
            element->mark_specified_style_owned();
        } else if (element->specified_style) {
            style_tree_destroy_owned(element->specified_style);
            element->specified_style = nullptr;
        }
        element->set_styles_resolved(false);
    }

    uint32_t id = retained_id ? retained_id : dom_document_alloc_node_id(doc);
    if (element->lifecycle_live && element->doc != doc &&
        !dom_node_registry_transfer(element->doc, doc, element, &id)) return nullptr;
    static_cast<DomNode*>(element)->id = id;
    element->node_type = DOM_NODE_ELEMENT;
    element->doc = lam::up(doc);

    // A null backing marks layout-only nodes; their embedded storage must never
    // be mistaken for a member of the Lambda tree.
    if (!native_element) {
        element->set_synthetic(true);
    }
    else {
        // Rebinding reused storage must also retire a prior synthetic identity.
        if (reinitializing) element->set_synthetic(false);
        if (native_element != &element->elmt) {
            element->node_flags &= ~DOM_NODE_FLAG_OWNS_MARK_BUFFERS;
            element->elmt = *native_element;  // shallow copy (items[], type, data pointers are shared)
            if (doc->input && doc->input->ui_mode) {
                // S12.1.3/D5.5.1: DOM writes and retirement cannot consume a retained pure value.
                if (!dom_snapshot_backing(doc, &element->elmt, native_element)) return nullptr;
            }
        }
    }

    // An unresolved display is semantically different from display:none; the
    // retired constructor used NONE and could suppress the first table resolve.
    element->display = {CSS_VALUE__UNDEF, CSS_VALUE__UNDEF};

    // Mutable DOM metadata is individually reclaimable document-pool storage;
    // keeping it in the node arena would defeat detached-node retirement.
    const TypeElmt* native_type = native_element ? (const TypeElmt*)native_element->type : nullptr;
    const char* qualified_tag = tag_name;
    if (native_type && native_type->ns && native_type->ns->name_prefix && *native_type->ns->name_prefix) {
        const char* uri = native_type->ns->original;
        const char* parsed_uri = xml_namespace_uses_html_names(uri)
            ? extract_element_attribute(native_element, "__lambda_ns_uri", nullptr) : nullptr;
        if (parsed_uri && !strcmp(parsed_uri, uri)) {
            // XHTML records the resolved URI and puts the local name in the typed tag.
            tag_name = qualified_tag = native_type->name.str;
        } else {
            qualified_tag = namespace_name_spelling(element->storage_pool(), native_type->ns, native_type->name, ':');
            if (!qualified_tag) return nullptr;
            NameId local_id = well_known_name_id(native_type->name);
            if (local_id != NAME_ID_NONE) {
                DomStyleRareExt* state = element->ensure_rare_ext();
                if (!state) {
                    pool_free(element->storage_pool(), (void*)qualified_tag);
                    return nullptr;
                }
                state->name_id = local_id;
            }
        }
    }
    bool named = dom_set_tag_name(element, qualified_tag, DomNode::tag_name_to_id(tag_name));
    if (qualified_tag != tag_name) pool_free(element->storage_pool(), (void*)qualified_tag);
    if (!named) return nullptr;

    // Create style trees (still use pool for AVL nodes)
    element->specified_style = lam::shared(style_tree_create(element->storage_pool()));
    if (!element->specified_style) {
        dom_clear_tag_name_override(element);
        return nullptr;
    }

    element->style_version = 1;
    element->set_needs_style_recompute(true);

    // Initialize cached attribute fields from native element (if exists)
    if (native_element) {
        // Cache ID attribute
        // Template-bound attributes can carry a runtime String even when their
        // shape field is not statically typed as one; the runtime lookup is the
        // authoritative source for selector caches during DOM reconstruction.
        String* id_attr = extract_element_attribute_item(native_element, "id").get_safe_string();
        if (id_attr && !memchr(id_attr->chars, 0, id_attr->len))
            dom_element_retain_id(element, lam::promote_to_pool(element->storage_pool(), id_attr->chars));

        String* classes = extract_element_attribute_item(native_element, "class").get_safe_string();
        if (classes) element->classes = lam::own(dom_parse_class_list(element->storage_pool(),
            {classes->chars, classes->len}, false));
    }

    if (!dom_node_registry_register(doc, element, sizeof(DomElement), true)) {
        dom_clear_tag_name_override(element);
        return nullptr;
    }
    dom_node_set_backing_source(doc, element, native_element);
    doc->services.element_count++;
    return element;
}

DomElement* dom_element_create(DomDocument* doc, const char* tag_name, Element* native_element) {
    return DomElement::create(doc, tag_name, native_element);
}

// fragment allocation belongs to the document node factory, independently of Range/layout (D9.1.3).
extern "C" DomElement* dom_document_fragment_create(DomDocument* doc) {
    if (!doc) return nullptr;
    return DomElement::create(doc, "#document-fragment", nullptr);
}

static DomElement* dom_create_backed_fragment(DomDocument* doc) {
    MarkBuilder builder(doc->input);
    Element* backing = builder.element("#document-fragment").final().element;
    return backing ? dom_element_create(doc, "#document-fragment", backing) : nullptr;
}

DomElement* dom_attach_template_contents(DomElement* host) {
    if (!dom_element_is_html_tag(host, MARKUP_NAME_TEMPLATE) || !host->doc ||
            !host->doc->input || host->template_contents()) return nullptr;
    DomStyleRareExt* host_state = host->ensure_rare_ext();
    if (!host_state) return nullptr;
    DomElement* fragment = dom_create_backed_fragment(host->doc);
    if (!fragment) return nullptr;
    DomStyleRareExt* fragment_state = fragment->ensure_rare_ext();
    if (!fragment_state) {
        dom_node_schedule_detached(host->doc, fragment);
        return nullptr;
    }
    // The native template owns its inert fragment across wrapper collection.
    fragment_state->template_content_host = lam::up(host);
    host_state->template_contents = lam::own(fragment);
    dom_node_cancel_detached(host->doc, fragment);
    return fragment;
}

DomElement* dom_attach_shadow_root(DomElement* host, DomShadowInit options) {
    if (!host || !host->doc || !host->doc->input || host->shadow_root_element()) return nullptr;
    ShadowStyle* host_state = host->ensure_shadow_style();
    if (!host_state) return nullptr;
    DomElement* root = dom_create_backed_fragment(host->doc);
    if (!root) return nullptr;
    ShadowStyle* state = root->ensure_shadow_style();
    if (!state) {
        dom_node_schedule_detached(host->doc, root);
        return nullptr;
    }
    state->closed = options.closed;
    state->delegates_focus = options.delegates_focus;
    state->manual_slot_assignment = options.manual_slot_assignment;
    state->clonable = options.clonable;
    state->serializable = options.serializable;
    state->declarative = options.declarative;
    // publish both links only after both groups have been allocated.
    state->host = lam::up(host);
    host_state->root = lam::own(root);
    dom_node_cancel_detached(host->doc, root);
    host->doc->js.has_shadow_roots = true;
    return root;
}

void dom_element_clear(DomElement* element) {
    if (!element) {
        return;
    }

    if (element->specified_style_shared()) {
        style_epoch_unbind_element(element);
        element->specified_style = lam::shared(style_tree_create(element->storage_pool()));
        element->mark_specified_style_owned();
    } else if (element->specified_style_borrowed()) {
        // A generated pseudo box may discard its view of the source tree, but
        // it must never clear declarations owned by the originating element.
        style_tree_release_borrow(element->specified_style);
        element->specified_style = lam::shared(style_tree_create(element->storage_pool()));
        element->mark_specified_style_owned();
    } else if (element->specified_style) {
        // Recascade runs inside the document pool's active lifetime; returning
        // its live style allocations here corrupts subsequent CSS allocations.
        style_tree_clear(element->specified_style);
    } else {
        element->specified_style = lam::shared(style_tree_create(element->storage_pool()));
        element->mark_specified_style_owned();
    }
    // Reset version tracking
    element->advance_style_version();
    element->set_needs_style_recompute(true);

    // Note: We don't free memory here since it's pool-allocated
    // The pool will handle cleanup
}

enum CssCustomSelection { CSS_CUSTOM_INLINE, CSS_CUSTOM_CASCADED,
    CSS_CUSTOM_PRESENTATION, CSS_CUSTOM_ANIMATION, CSS_CUSTOM_ALL };

struct CssCustomPropertyIndexEntry {
    StrView name;
    CssCustomProp* property;
    size_t order;
};

struct CssCustomPropertyIndex {
    lam::Up<CssCustomProp> source;
    lam::OwnArr<CssCustomPropertyIndexEntry> entries;
    size_t count;
};

void dom_element_invalidate_custom_property_index(DomElement* element) {
    CssCustomPropertyIndex* index = element && element->rare_ext
        ? element->rare_ext->custom_property_index.get() : nullptr;
    if (!index) return;
    // names and candidates borrow declaration storage; retire before recascade frees it (D5.5.1).
    pool_free(element->storage_pool(), index->entries);
    pool_free(element->storage_pool(), index);
    element->rare_ext->custom_property_index = nullptr;
}

CssCustomProp* DomElement::prepend_css_variable(const char* name) {
    DomStyleRareExt* state = ensure_rare_ext();
    if (!state) return nullptr;
    // the list and index follow the node's physical owner through adoption (D5.5.1).
    CssCustomProp* entry = (CssCustomProp*)pool_calloc(storage_pool(), sizeof(CssCustomProp));
    if (!entry) return nullptr;
    entry->name = lam::up(name);
    dom_element_invalidate_custom_property_index(this);
    entry->next = state->css_variables;
    state->css_variables = lam::own(entry);
    return entry;
}

static bool dom_element_custom_property_selected(const CssCustomProp* prop,
    CssCustomSelection selection, const char* name = nullptr, const void* effect = nullptr) {
    const CssDeclaration* declaration = prop->declaration;
    if (name && !css_custom_property_name_matches(prop->name, name)) return false;
    if (selection == CSS_CUSTOM_ALL) return true;
    if (selection == CSS_CUSTOM_ANIMATION) return prop->animation_owner == effect;
    if (prop->animation_owner) return false;
    bool presentation = declaration && declaration->presentation_value;
    if (selection == CSS_CUSTOM_PRESENTATION) return presentation;
    bool is_inline = declaration && declaration->specificity.inline_style != 0;
    return !presentation && is_inline == (selection == CSS_CUSTOM_INLINE);
}

static bool dom_element_clear_custom_properties(DomElement* element,
    CssCustomSelection selection, const char* name = nullptr,
    const CssDeclaration* keep = nullptr, const void* effect = nullptr) {
    if (!element || !element->doc || !element->rare_ext) return false;
    bool removed = false;
    lam::Own<CssCustomProp>* slot = &element->rare_ext->css_variables;
    while (*slot) {
        CssCustomProp* prop = *slot;
        if (prop->declaration == keep || !dom_element_custom_property_selected(prop, selection, name, effect)) {
            slot = &prop->next;
            continue;
        }
        if (!removed) dom_element_invalidate_custom_property_index(element);
        *slot = prop->next;
        if (prop->declaration && prop->declaration->tree_owned_record)
            css_declaration_destroy_owned(prop->declaration,
                                           element->storage_pool());
        pool_free(element->storage_pool(), prop);
        removed = true;
    }
    return removed;
}

void dom_element_clear_cascaded_styles(DomElement* element) {
    if (!element) return;
    if (!element->doc) {
        log_error("drawing recascade element missing document: element=%p tag=%s parent=%p",
                  (void*)element, element->tag_name() ? element->tag_name() : "?",
                  (void*)element->parent);
        return;
    }

    bool changed = dom_element_clear_custom_properties(element, CSS_CUSTOM_CASCADED);
    if (element->specified_style_shared()) {
        // Canonical trees never contain inline declarations, so detaching is
        // sufficient and avoids materializing declarations that are discarded.
        style_epoch_unbind_element(element);
        element->specified_style = lam::shared(style_tree_create(element->storage_pool()));
        element->mark_specified_style_owned();
        changed = true;
    } else if (element->specified_style_borrowed()) {
        // retained pseudo boxes must keep borrowing the source pseudo-style tree;
        // detaching here leaves reused boxes with an empty tree after recascade.
        return;
    } else if (element->specified_style) {
        if (style_tree_has_local_declarations(element->specified_style)) {
            // Inline declarations are live DOM state. Reparse-on-recascade both
            // lost CSSOM writes and grew the document pool on every hover event.
            changed = style_tree_remove_non_inline_declarations(
                element->specified_style);
        } else if (!style_tree_is_empty(element->specified_style)) {
            // The principal specified tree has no registered borrowers. Replace
            // it as one exclusive owner so a full recascade cannot retain the
            // discarded declaration graph until document teardown.
            StyleTree* replacement = style_tree_create(element->storage_pool());
            if (!replacement) return;
            style_tree_destroy_owned(element->specified_style);
            element->specified_style = lam::shared(replacement);
            element->mark_specified_style_owned();
            changed = true;
        }
    } else {
        element->specified_style = lam::shared(style_tree_create(element->storage_pool()));
        element->mark_specified_style_owned();
    }
    if (changed) {
        element->advance_style_version();
        element->set_needs_style_recompute(true);
    }
}

static void dom_element_refresh_borrowed_style(DomElement* element) {
    // derived pseudo cascades must not turn a measurement into an authored subtree edit.
    element->set_styles_resolved(false);
    element->set_flag(ELMT_FLAG_NEEDS_STYLE_RECOMPUTE, true);
    element->style_version++;
    element->intrinsic_input_revision++;
    element->set_has_cached_intrinsic_widths(false);
}

void dom_element_borrow_specified_style(DomElement* element, StyleTree* style) {
    if (!element) return;
    if (element->specified_style_shared()) {
        style_epoch_unbind_element(element);
    } else if (element->specified_style_borrowed()) {
        if (element->specified_style == style) {
            dom_element_refresh_borrowed_style(element);
            return;
        }
        style_tree_release_borrow(element->specified_style);
        element->specified_style = nullptr;
        element->mark_specified_style_owned();
    } else if (!element->specified_style_borrowed() && element->specified_style &&
               element->specified_style != style) {
        style_tree_destroy_owned(element->specified_style);
    }
    // Generated pseudo elements are views over their source declarations; the
    // source element remains the sole owner across view retirement and rebuild.
    element->specified_style = lam::shared(style);
    if (style) {
        style_tree_acquire_borrow(style);
        element->mark_specified_style_borrowed();
    }
    else element->mark_specified_style_owned();
    // Borrowing changes the cascade input. A retained generated box may have
    // just inherited its host's font, so it must reapply its own declarations.
    dom_element_refresh_borrowed_style(element);
}

void dom_element_destroy(DomElement* element) {
    if (!element) {
        return;
    }

    if (element->specified_style_shared()) {
        style_epoch_unbind_element(element);
    } else if (element->specified_style_borrowed()) {
        style_tree_release_borrow(element->specified_style);
        element->specified_style = nullptr;
        element->mark_specified_style_owned();
    } else if (element->specified_style) {
        style_tree_destroy_owned(element->specified_style);
        element->specified_style = nullptr;
    }

    // Clear cached fields (but don't free - owned by pool/element)
    dom_clear_tag_name_override(element);
    dom_element_clear_id(element);
    element->classes = nullptr;

    // The embedded Lambda Element's storage is managed by Input/Arena.
    // Note: The element structure itself is pool-allocated,
    // so it will be freed when the pool is destroyed
}

struct DomInlineDeclarations : DomDocumentResourceData {
    Pool* owner_pool;
    Pool* pool;
    CssRule rule;
    bool updating;
};

static void dom_inline_declarations_reset(DomInlineDeclarations* block) {
    if (block->pool) mem_pool_destroy(block->pool);
    block->pool = nullptr;
    block->rule = {};
}

static void dom_inline_declarations_destroy(DomDocumentResourceData* resource) {
    DomInlineDeclarations* block = (DomInlineDeclarations*)resource;
    dom_inline_declarations_reset(block);
    pool_free(block->owner_pool, block);
}

static void dom_element_clear_inline_declaration_block(DomElement* element) {
    if (element->rare_ext && element->rare_ext->inline_declarations)
        dom_inline_declarations_reset(element->rare_ext->inline_declarations);
}

CssRule* dom_element_inline_declaration_block(DomElement* element) {
    DomInlineDeclarations* block = element && element->rare_ext
        ? element->rare_ext->inline_declarations : nullptr;
    return block && block->pool ? &block->rule : nullptr;
}

bool dom_element_commit_inline_declarations(DomElement* element, CssRule* rule, const char* text) {
#ifdef LAMBDA_NO_CSS_INPUT
    return false;
#else
    if (!element || !element->doc || !rule || !text) return false;
    DomStyleRareExt* ext = element->ensure_rare_ext();
    if (!ext) return false;
    DomInlineDeclarations* block = ext->inline_declarations;
    if (!block) {
        block = (DomInlineDeclarations*)pool_calloc(element->storage_pool(), sizeof(DomInlineDeclarations));
        if (!block) return false;
        block->owner_pool = element->storage_pool();
        if (!dom_document_add_resource(element->storage_owner(), block, dom_inline_declarations_destroy)) {
            pool_free(element->storage_pool(), block);
            return false;
        }
        ext->inline_declarations = lam::up(block);
    }
    Pool* pool = mem_pool_create((MemContext*)element->doc->services.mem_ctx, MEM_ROLE_CSS, "css.inline.authored");
    if (!pool) return false;
    CssRule next = {};
    next.pool = pool;
    next.type = CSS_RULE_STYLE;
    size_t count = rule->data.style_rule.declaration_count;
    next.data.style_rule.declarations = count ? (CssDeclaration**)pool_calloc(pool, count * sizeof(CssDeclaration*)) : nullptr;
    if (count && !next.data.style_rule.declarations) {mem_pool_destroy(pool); return false;}
    for (size_t i = 0; i < count; i++) {
        CssDeclaration* copy = css_declaration_snapshot(rule->data.style_rule.declarations[i], pool);
        if (!copy) {mem_pool_destroy(pool); return false;}
        next.data.style_rule.declarations[next.data.style_rule.declaration_count++] = copy;
    }
    Pool* previous_pool = block->pool;
    CssRule previous_rule = block->rule;
    block->pool = pool;
    block->rule = next;
    // CSSOM's updating flag keeps attribute serialization from reparsing raw DOMString names.
    block->updating = true;
    bool changed = element->set_attribute("style", text);
    block->updating = false;
    if (!changed) {
        block->pool = previous_pool;
        block->rule = previous_rule;
        mem_pool_destroy(pool);
        return false;
    }
    if (previous_pool) mem_pool_destroy(previous_pool);
    return true;
#endif
}

DomStyleExt* DomElement::ensure_ext() {
    if (!ext) {
        Pool* pool = storage_pool();
        if (pool) ext = lam::own((DomStyleExt*)pool_calloc(pool, sizeof(DomStyleExt)));
    }
    return ext;
}

void DomElement::release_ext() {
    if (!ext) return;
    release_pseudo_style_group();
    lam::free_owned(storage_pool(), ext);
}

// slot zero is absence; a published reset is immutable until its physical document retires.
struct DomSharedPseudoResets {
    static constexpr unsigned capacity = 15;
    lam::Own<StyleTree> styles[capacity];
    unsigned count;
};

unsigned DomElement::shared_pseudo_reset_slot(PseudoStyleKind kind) const {
    if (kind > PSEUDO_STYLE_AFTER) return 0;
    return (shared_pseudo_reset_slots >> (kind * 4u)) & 15u;
}

void DomElement::set_shared_pseudo_reset_slot(PseudoStyleKind kind, unsigned slot) {
    if (kind > PSEUDO_STYLE_AFTER) return;
    unsigned shift = kind * 4u;
    shared_pseudo_reset_slots = (shared_pseudo_reset_slots & ~(15u << shift)) | (slot << shift);
}

StyleTree* DomElement::shared_pseudo_style(PseudoStyleKind kind) const {
    unsigned slot = shared_pseudo_reset_slot(kind);
    if (!slot) return nullptr;
    // adopted nodes retain the document that owns their published style slots (D5.5.1).
    return storage_owner()->services.shared_pseudo_resets->styles[slot - 1];
}

PseudoStyle* DomElement::ensure_pseudo_style_group() {
    DomStyleExt* slots = ensure_ext();
    if (!slots) return nullptr;
    if (!slots->pseudo_styles) {
        slots->pseudo_styles = lam::own((PseudoStyle*)pool_calloc(storage_pool(), sizeof(PseudoStyle)));
        if (!slots->pseudo_styles) {
            if (slots->empty()) release_ext();
            return nullptr;
        }
        node_flags |= DOM_NODE_FLAG_PRIVATE_PSEUDO_STYLES;
    }
    return slots->pseudo_styles;
}

void DomElement::release_pseudo_style_group() {
    PseudoStyle* group = pseudo_style_group();
    if (!group) return;
    for (auto& slot : group->styles) {
        if (slot) style_tree_retire_borrow_source(slot);
    }
    lam::free_owned(storage_pool(), ext->pseudo_styles);
    node_flags &= ~DOM_NODE_FLAG_PRIVATE_PSEUDO_STYLES;
}

lam::Own<StyleTree>* DomElement::pseudo_style_slot(PseudoStyleKind kind) {
    StyleTree* shared = shared_pseudo_reset_slots ? shared_pseudo_style(kind) : nullptr;
    StyleTree* copy = shared ? style_tree_clone_owned(shared, storage_pool()) : nullptr;
    if (shared && !copy) return nullptr;
    PseudoStyle* group = ensure_pseudo_style_group();
    if (!group) {
        if (copy) style_tree_destroy_owned(copy);
        return nullptr;
    }
    if (copy) {
        // promote before applying an override so the reset keeps its original cascade rank.
        group->styles[kind] = lam::own(copy);
        set_shared_pseudo_reset_slot(kind, 0);
    }
    return &group->styles[kind];
}

void DomElement::set_pseudo_style(PseudoStyleKind kind, StyleTree* style) {
    if (style && style == shared_pseudo_style(kind)) return;
    PseudoStyle* group = style ? ensure_pseudo_style_group() : pseudo_style_group();
    if (style && !group) return;
    if (group) {
        lam::Own<StyleTree>& slot = group->styles[kind];
        if (slot && slot != style) style_tree_retire_borrow_source(slot);
        slot = lam::own(style);
    }
    set_shared_pseudo_reset_slot(kind, 0);
}

static void dom_attribute_arena_destroy(DomDocumentResourceData* resource) {
    arena_destroy(reinterpret_cast<Arena*>(resource));
}

Arena* dom_element_attribute_arena(DomDocument* document, DomElement* occurrence) {
    if (!occurrence->occurrence_source) {
        occurrence->occurrence_source = lam::own((DomOccurrenceSource*)pool_calloc(
            document->document_pool, sizeof(DomOccurrenceSource)));
        if (!occurrence->occurrence_source) return nullptr;
    }
    auto* storage = occurrence->occurrence_source.get();
    if (storage->attribute_storage) return storage->attribute_storage;

    // start small for a private field chain. Large numeric buffers grow this
    // region on demand. Both retire with the occurrence (D5.5.1).
    Arena* arena = arena_create(1024, ARENA_MAX_CHUNK_SIZE);
    if (!arena) return nullptr;
    if (!dom_document_add_resource(document, reinterpret_cast<DomDocumentResourceData*>(arena),
            dom_attribute_arena_destroy)) {
        arena_destroy(arena);
        return nullptr;
    }
    storage->attribute_storage = arena;
    return arena;
}

void dom_element_release_retired_storage(DomElement* element) {
    if (!element || !element->doc) return;
    // no live Attr wrapper can reach an owner selected for retirement; keep detached values intact.
    while (element->rare_ext && element->rare_ext->attribute_nodes)
        dom_attribute_node_detach(element->rare_ext->attribute_nodes);
    Element* backing_source = dom_node_backing_source(
        element->doc, static_cast<DomNode*>(element));
    if (element->doc->element_dom_map && backing_source &&
            element_dom_map_lookup(element->doc->element_dom_map, backing_source) == element) {
        // Reconcile lookup values are raw DOM pointers; remove the Lambda key
        // before recycling, without erasing a newer occurrence's mapping.
        element_dom_map_remove(element->doc->element_dom_map,
                               backing_source);
    }
    if (element->specified_style_shared()) {
        style_epoch_unbind_element(element);
    } else if (element->specified_style_borrowed()) {
        style_tree_release_borrow(element->specified_style);
        element->specified_style = nullptr;
        element->mark_specified_style_owned();
    } else if (element->specified_style) {
        style_tree_destroy_owned(element->specified_style);
        element->specified_style = nullptr;
    }
    dom_element_release_cached_id(element);
    dom_element_release_cached_classes(element);
    dom_clear_tag_name_override(element);
    dom_element_clear_synthetic_attributes(element);
    dom_element_clear_custom_properties(element, CSS_CUSTOM_ALL);
    dom_element_invalidate_custom_property_index(element);
    style_epoch_selection_clear_element(element);
    // retirement releases both the authored pool and its document resource registration (D5.5.1).
    if (element->rare_ext && element->rare_ext->inline_declarations)
        dom_document_release_resource(element->storage_owner(), element->rare_ext->inline_declarations);
    if (element->occurrence_source && element->occurrence_source->attribute_storage)
        dom_document_release_resource(element->storage_owner(),
            reinterpret_cast<DomDocumentResourceData*>(element->occurrence_source->attribute_storage));
    if (element->node_flags & DOM_NODE_FLAG_OWNS_MARK_BUFFERS) {
        // only a deep-copied occurrence owns these slots. Parser wrappers can
        // borrow both buffers, and an adopted node keeps its physical Input.
        Input* owner = element->storage_owner()->input;
        Element& copy = element->elmt;
        if (owner && pool_owns(owner->pool, copy.data)) pool_free(owner->pool, copy.data);
        if (owner && copy.items && arena_owns(owner->arena, copy.items))
            arena_retire(owner->arena, copy.items, (size_t)copy.capacity * sizeof(Item));
    }
    lam::free_owned(element->storage_pool(), element->occurrence_source);
    // pre-layout image loads can allocate a style before the view teardown can see it
    lam::free_owned(element->storage_pool(), element->embed);
    element->release_ext();
    if (element->rare_ext) {
        // the snapshot and its dynamic tracks survive relayout, then retire together.
        CssTransitionElemState* transition = element->transition_state_prop();
        if (transition) {
            pool_free(transition->pool, transition->tracks);
            pool_free(transition->pool, transition);
        }
        element->set_transition_state_prop(nullptr);
        if (DomAttributeCache* attrs = element->attribute_cache()) {
            pool_free(element->storage_pool(), attrs->attribute_names_cache);
            lam::free_owned(element->storage_pool(), element->rare_ext->attributes);
        }
        lam::free_owned(element->storage_pool(), element->rare_ext->fragment_geometry);
        if (element->is_in_top_layer()) dom_top_layer_remove(element);
        lam::free_owned(element->storage_pool(), element->rare_ext->popover);
        lam::free_owned(element->storage_pool(), element->rare_ext->shadow);
        pool_free(element->storage_pool(), element->rare_ext->signaled_slot_assignment.get());
        pool_free(element->storage_pool(), element->rare_ext);
        element->rare_ext = nullptr;
    }
}

// ============================================================================
// Attribute Management
// ============================================================================

// Helper: lowercase attribute name into buffer (HTML5 spec: attribute names are case-insensitive)
static const char* lowercase_attr_name(const char* name, char* buf, size_t buf_size) {
    size_t i = 0;
    for (; name[i] && i < buf_size - 1; i++) {
        buf[i] = (name[i] >= 'A' && name[i] <= 'Z') ? (char)(name[i] + 0x20) : name[i];
    }
    buf[i] = '\0';
    return buf;
}

static void dom_element_clear_synthetic_attributes(DomElement* element) {
    if (!element || !element->attribute_cache() || !element->doc ||
        !element->storage_pool()) {
        return;
    }
    DomAttributeCache* data = element->attribute_cache();
    for (int i = 0; i < data->synthetic_attribute_count; i++) {
        pool_free(element->storage_pool(),
                  (void*)data->synthetic_attributes[i].name);
        pool_free(element->storage_pool(),
                  (void*)data->synthetic_attributes[i].value);
    }
    pool_free(element->storage_pool(), data->synthetic_attributes);
    data->synthetic_attributes = nullptr;
    data->synthetic_attribute_count = 0;
    data->synthetic_attribute_capacity = 0;
}

static int dom_element_find_synthetic_attribute(DomElement* element,
                                                const char* lower_name) {
    if (!element || !element->attribute_cache() || !lower_name) return -1;
    DomAttributeCache* data = element->attribute_cache();
    for (int i = 0; i < data->synthetic_attribute_count; i++) {
        const char* candidate = data->synthetic_attributes[i].name;
        if (candidate && strcmp(candidate, lower_name) == 0) return i;
    }
    return -1;
}

static bool dom_element_set_synthetic_attribute(DomElement* element,
                                                const char* lower_name,
                                                StrView value) {
    if (!element || !element->doc || !element->storage_pool() ||
        !lower_name || !value.str) {
        return false;
    }
    DomAttributeCache* data = element->ensure_attribute_cache();
    if (!data) return false;
    int index = dom_element_find_synthetic_attribute(element, lower_name);
    if (index >= 0) {
        char* next_value = pool_dup_n(element->storage_pool(), value.str, value.length);
        if (!next_value) return false;
        pool_free(element->storage_pool(),
                  (void*)data->synthetic_attributes[index].value);
        data->synthetic_attributes[index].value = lam::own((const char*)next_value);
        data->synthetic_attributes[index].value_length = value.length;
        return true;
    }
    if (data->synthetic_attribute_count == data->synthetic_attribute_capacity) {
        if (!lam::pool_grow_array(element->storage_pool(),
                                  &data->synthetic_attributes,
                                  &data->synthetic_attribute_capacity,
                                  data->synthetic_attribute_count + 1, 4)) return false;
    }
    char* name_copy = pool_strdup(element->storage_pool(), lower_name);
    char* value_copy = pool_dup_n(element->storage_pool(), value.str, value.length);
    if (!name_copy || !value_copy) {
        pool_free(element->storage_pool(), name_copy);
        pool_free(element->storage_pool(), value_copy);
        return false;
    }
    data->synthetic_attributes[data->synthetic_attribute_count++] = {
        lam::own((const char*)name_copy), lam::own((const char*)value_copy), value.length
    };
    return true;
}

static bool dom_element_remove_synthetic_attribute(DomElement* element,
                                                   const char* lower_name) {
    int index = dom_element_find_synthetic_attribute(element, lower_name);
    if (index < 0 || !element || !element->attribute_cache() || !element->doc ||
        !element->storage_pool()) {
        return false;
    }
    DomAttributeCache* data = element->attribute_cache();
    pool_free(element->storage_pool(),
              (void*)data->synthetic_attributes[index].name);
    pool_free(element->storage_pool(),
              (void*)data->synthetic_attributes[index].value);
    for (int i = index + 1; i < data->synthetic_attribute_count; i++) {
        data->synthetic_attributes[i - 1] = data->synthetic_attributes[i];
    }
    data->synthetic_attribute_count--;
    return true;
}

static bool dom_element_clear_inline_style_declarations(DomElement* element) {
    if (!element || !element->specified_style) {
        return false;
    }
    if (!style_epoch_ensure_owned(element)) return false;
    bool removed = style_tree_remove_inline_declarations(element->specified_style);
    return dom_element_clear_custom_properties(element, CSS_CUSTOM_INLINE) || removed;
}

static void dom_element_reset_clean_checkedness(DomElement* element, const char* name) {
    // The attribute supplies the default only while checkedness is clean.
    if (element->has_input_checkedness() && !element->checked_dirty() &&
        strcmp(name, "checked") == 0) element->clear_input_checkedness();
}

static void dom_element_attribute_did_set(DomElement* element,
                                          const char* lower_name,
                                          StrView value, bool same_value, bool added) {
    if (!element || !element->doc || !lower_name || !value.str) return;
    if (added) dom_element_reset_clean_checkedness(element, lower_name);
    if (strcmp(lower_name, "id") == 0) {
        dom_element_release_cached_id(element);
        size_t length;
        const char* id_attr = dom_element_attribute_value_ns(element, "", "id", &length);
        if (id_attr && !memchr(id_attr, 0, length)) {
            dom_element_retain_id(element, lam::promote_to_pool(
                element->storage_pool(), id_attr));
        }
    } else if (strcmp(lower_name, "class") == 0) {
        // the incoming value can point to a name in the cache being replaced.
        DomClassList* classes = dom_parse_class_list(element->storage_pool(), value, true);
        dom_element_release_cached_classes(element);
        element->classes = lam::own(classes);
    } else if (strcmp(lower_name, "style") == 0) {
        DomInlineDeclarations* block = element->rare_ext ? element->rare_ext->inline_declarations : nullptr;
        if (same_value && !(block && block->updating)) return;
        dom_element_clear_inline_style_declarations(element);
        if (!(block && block->updating)) dom_element_clear_inline_declaration_block(element);
        if (value.length) dom_element_apply_inline_style(element, value);
    }
    element->advance_style_version();
    element->set_needs_style_recompute(true);
}

static void dom_element_attribute_did_remove(DomElement* element,
                                             const char* lower_name) {
    if (!element || !lower_name) return;
    dom_element_reset_clean_checkedness(element, lower_name);
    if (strcmp(lower_name, "id") == 0) {
        dom_element_release_cached_id(element);
    } else if (strcmp(lower_name, "class") == 0) {
        dom_element_release_cached_classes(element);
    } else if (strcmp(lower_name, "style") == 0) {
        dom_element_clear_inline_style_declarations(element);
        dom_element_clear_inline_declaration_block(element);
    } else if (strcmp(lower_name, "open") == 0 && element->is_dialog_modal()) {
        // direct attribute removal bypasses dialog.close(). End modality for
        // selectors and top-layer focus checks before a non-modal reopen.
        element->set_dialog_modal(false);
        dom_top_layer_remove(element);
    }
    element->advance_style_version();
    element->set_needs_style_recompute(true);
}

// The stored key an attribute query names, lowercasing into `lower`. HTML
// stores attribute names lowercased, so a query matches case-insensitively;
// SVG and other foreign content keep their case (`viewBox`, `gradientUnits`,
// as the parser and Lambda templates spell them), and DOM §4.9 lowercases a
// queried name only for HTML elements, so a name stored exactly as asked wins.

static const char* dom_cstr_attribute(const char* value, size_t* length) {
    if (length) *length = value ? strlen(value) : 0;
    return value;
}

static const char* dom_element_stored_attribute(DomElement* element, const char* key,
                                                size_t* value_length) {
    if (value_length) *value_length = 0;
    bool namespace_uri = is_namespace_uri_attribute(key);
    if (namespace_uri) {
        if (const char* uri = direct_namespace_uri(element)) return dom_cstr_attribute(uri, value_length);
    } else if (key[0] == '_' && !strcmp(key, "__lambda_ns_local_name")) {
        // keep the private getter as a projection of the tag, even for older Mark input.
        return dom_cstr_attribute(element->local_name(), value_length);
    }
    // recorded public attributes do not replace the private expanded-name metadata.
    if (!dom_attribute_is_internal(key) && element->has_recorded_attributes()) {
        for (DomNamespacedAttribute* attr = element->attribute_cache()->namespaced_attributes; attr; attr = attr->next) {
            if (!attr->active || strcmp(attr->qualified_name, key)) continue;
            if (value_length) *value_length = attr->value_length;
            return attr->value;
        }
        return nullptr;
    }
    if (!element->is_synthetic()) {
        // strings and numeric attributes share one lexical-QName lookup;
        // absent private namespace probes previously searched the shape twice.
        Item item = extract_element_attribute_item(dom_element_to_element(element), key);
        String* value = item.get_safe_string();
        if (value) {
            if (namespace_uri) {
                const TypeElmt* type = (const TypeElmt*)dom_element_to_element(element)->type;
                // parser-produced metadata shares the typed namespace's already interned spelling.
                if (!type || !type->ns || type->ns->original != value->chars)
                    return dom_cstr_attribute(dom_resolved_namespace_uri(element, value->chars), value_length);
            }
            if (value_length) *value_length = value->len;
            return value->chars;
        }
        ItemReader scalar(item.to_const());
        DomDocument* owner = element->storage_owner();
        if (scalar.isNumber() && scalar.getType() != LMD_TYPE_COMPLEX &&
                owner) {
            // dom text borrows document-owned interned bytes, never a temporary numeric home.
            StringBuf* text = stringbuf_new(element->storage_pool());
            if (!text) return nullptr;
            format_number(text, scalar.item());
            String* stored = namespace_uri ? namespace_uri_intern(dom_name_pool(owner), text->str->chars)
                : dom_attribute_value(owner, nullptr, {text->str->chars, text->length});
            stringbuf_free(text);
            if (value_length && stored) *value_length = stored->len;
            return stored ? stored->chars : nullptr;
        }
    }
    int index = dom_element_find_synthetic_attribute(element, key);
    if (index < 0) return nullptr;
    const DomSyntheticAttribute& attr = element->attribute_cache()->synthetic_attributes[index];
    if (value_length) *value_length = attr.value_length;
    return attr.value;
}

static const char* dom_element_attr_key(DomElement* element, const char* name,
                                        char* lower, size_t lower_size) {
    // Layout and scene sampling repeatedly request canonical keys. Those
    // keys can use the caller's bytes without a lowercase copy or comparison.
    for (size_t i = 0; i + 1 < lower_size; i++) {
        char c = name[i];
        if (!c) return name;
        if (c >= 'A' && c <= 'Z') break;
    }
    if ((element->doc && element->doc->xml_document) ||
        strcmp(dom_element_namespace_uri(element), "http://www.w3.org/1999/xhtml") != 0) return name;
    bool stored_exact = element->is_synthetic()
        ? dom_element_find_synthetic_attribute(element, name) >= 0
        : markup_attribute_field((TypeMap*)dom_element_to_element(element)->type, name) != nullptr;
    return stored_exact ? name : lowercase_attr_name(name, lower, lower_size);
}

static DomNamespacedAttribute* dom_first_recorded_attribute(DomElement* element, const char* name) {
    for (DomNamespacedAttribute* attr = dom_element_namespaced_attributes(element); attr; attr = attr->next)
        if (attr->active && strcmp(attr->qualified_name, name) == 0) return attr;
    return nullptr;
}

static bool dom_element_record_all_attributes(DomElement* element) {
    if (!element) return false;
    DomAttributeCache* ext = element->ensure_attribute_cache();
    if (!ext) return false;
    if (ext->attributes_are_recorded) return true;
    int count = 0;
    const char** names = element->attribute_names(&count);
    // D5.5.1: the ordered list owns distinct expanded names; Mark mirrors only the first QName.
    lam::Own<DomNamespacedAttribute> remainder = ext->namespaced_attributes;
    ext->namespaced_attributes = nullptr;
    lam::Own<DomNamespacedAttribute>* tail = &ext->namespaced_attributes;
    for (int index = 0; names && index < count; index++) {
        lam::Own<DomNamespacedAttribute>* link = &remainder;
        while (*link && (!(*link)->active || strcmp((*link)->qualified_name, names[index])))
            link = &(*link)->next;
        if (*link) {
            DomNamespacedAttribute* attr = link->get();
            *link = attr->next;
            attr->next = nullptr;
            *tail = lam::own(attr);
            tail = &attr->next;
        } else {
            const char* local = nullptr;
            const char* uri = dom_element_attribute_namespace_uri(element, names[index], &local);
            StrView value = {};
            value.str = dom_element_stored_attribute(element, names[index], &value.length);
            if (!dom_element_record_namespaced_attribute(element, uri ? uri : "", names[index], value)) {
                *tail = remainder;
                return false;
            }
            while (*tail) tail = &(*tail)->next;
        }
    }
    *tail = remainder;
    ext->attributes_are_recorded = true;
    return true;
}

const char* dom_element_find_qualified_attribute(DomElement* element,
        const char* namespace_uri, const char* local_name) {
    if (!element || !local_name) return nullptr;
    const char* wanted = namespace_uri ? namespace_uri : "";
    for (DomNamespacedAttribute* attr = dom_element_namespaced_attributes(element); attr; attr = attr->next)
        if (attr->active && strcmp(attr->namespace_uri, wanted) == 0 &&
            strcmp(attr->local_name, local_name) == 0) return attr->qualified_name;
    if (element->has_recorded_attributes()) return nullptr;
    int count = 0;
    const char** names = element->attribute_names(&count);
    for (int index = 0; names && index < count; index++) {
        const char* local = nullptr;
        const char* uri = dom_element_attribute_namespace_uri(element, names[index], &local);
        if (uri && local && strcmp(uri, wanted) == 0 && strcmp(local, local_name) == 0) return names[index];
    }
    return nullptr;
}

const char* dom_element_attribute_value_ns(DomElement* element,
        const char* namespace_uri, const char* local_name, size_t* value_length) {
    if (value_length) *value_length = 0;
    if (!element || !local_name) return nullptr;
    const char* wanted = namespace_uri ? namespace_uri : "";
    DomNamespacedAttribute* attr = dom_element_find_namespaced_attribute(element, wanted, local_name);
    if (attr && attr->value) {
        if (value_length) *value_length = attr->value_length;
        return attr->value;
    }
    if (element->has_recorded_attributes()) return nullptr;
    if (!*wanted && !dom_element_namespaced_attributes(element) && !strchr(local_name, ':'))
        return dom_element_stored_attribute(element, local_name, value_length);
    const char* qualified = dom_element_find_qualified_attribute(element, wanted, local_name);
    return qualified ? element->get_attribute(qualified, value_length) : nullptr;
}

static bool dom_attribute_name_present(const char* name) {
    return name && name[0] != '\0';
}

bool dom_attribute_node_set_value(DomAttr* attribute, StrView value) {
    if (!attribute || !attribute->doc || !value.str) return false;
    if (attribute->value && str_eq(attribute->value, attribute->value_length, value.str, value.length)) return true;
    Pool* pool = attribute->storage_pool;
    char* copy = pool_dup_n(pool, value.str, value.length);
    if (!copy) return false;
    if (attribute->value) pool_free(pool, (void*)attribute->value.get());
    attribute->value = lam::own(copy);
    attribute->value_length = value.length;
    return true;
}

DomAttr* dom_attribute_node_create(DomDocument* document, const char* namespace_uri,
    const char* qualified_name, const char* value) {
    return dom_attribute_node_create(document, namespace_uri, qualified_name,
        value ? strview_from_cstr(value) : StrView{});
}

DomAttr* dom_attribute_node_create(DomDocument* document, const char* namespace_uri,
    const char* qualified_name, StrView value) {
    if (!document || !document->node_arena || !qualified_name || !value.str) return nullptr;
    const char* uri = dom_intern_namespace_uri(document, namespace_uri);
    if (!uri) return nullptr;
    DomAttr* attribute = (DomAttr*)arena_calloc(document->node_arena, sizeof(DomAttr));
    if (!attribute) return nullptr;
    attribute->node_type = DOM_NODE_ATTRIBUTE;
    attribute->id = dom_document_alloc_node_id(document);
    attribute->doc = lam::up(document);
    attribute->storage_document = lam::up(document);
    Pool* pool = document->document_pool;
    attribute->storage_pool = pool;
    const char* colon = *uri ? strchr(qualified_name, ':') : nullptr;
    attribute->namespace_uri = lam::up(uri);
    attribute->qualified_name = lam::own(pool_strdup(pool, qualified_name));
    attribute->local_name = lam::own(pool_strdup(pool, colon ? colon + 1 : qualified_name));
    if (colon) {
        char* prefix = pool_strdup(pool, qualified_name);
        if (prefix) prefix[colon - qualified_name] = '\0';
        attribute->prefix = lam::own(prefix);
    }
    if (!attribute->qualified_name || !attribute->local_name ||
        (colon && !attribute->prefix) || !dom_attribute_node_set_value(attribute, value)) return nullptr;
    return dom_node_registry_register(document, attribute, sizeof(DomAttr), true) ? attribute : nullptr;
}

void dom_attribute_node_detach(DomAttr* attribute) {
    DomElement* owner = attribute ? attribute->owner_element.get() : nullptr;
    if (!owner) return;
    DomAttr* previous = nullptr;
    for (DomAttr* current = owner->rare_ext ? owner->rare_ext->attribute_nodes.get() : nullptr;
         current; current = current->attribute_next) {
        if (current == attribute) {
            if (previous) previous->attribute_next = attribute->attribute_next;
            else owner->rare_ext->attribute_nodes = attribute->attribute_next;
            break;
        }
        previous = current;
    }
    attribute->owner_element = nullptr;
    attribute->attribute_next = nullptr;
    if (attribute->owner_changed) attribute->owner_changed(attribute);
    dom_node_schedule_detached(attribute->doc, attribute);
}

void dom_attribute_node_release_retired_storage(DomAttr* attribute) {
    // values and names belong to the physical source pool even after adoption (D5.5.1).
    const char* fields[] = {attribute->qualified_name.get(),
        attribute->local_name.get(), attribute->prefix.get(), attribute->value.get()};
    for (const char* field : fields) if (field) pool_free(attribute->storage_pool, (void*)field);
    attribute->namespace_uri = nullptr;
    attribute->qualified_name = nullptr;
    attribute->local_name = nullptr;
    attribute->prefix = nullptr;
    attribute->value = nullptr;
    attribute->value_length = 0;
}

void dom_attribute_node_attach(DomElement* element, DomAttr* attribute) {
    if (!element || !attribute || attribute->owner_element == element) return;
    DomStyleRareExt* extension = element->ensure_rare_ext();
    if (!extension) return;
    dom_attribute_node_detach(attribute);
    attribute->owner_element = lam::up(element);
    attribute->attribute_next = extension->attribute_nodes;
    extension->attribute_nodes = lam::up(attribute);
    dom_node_cancel_detached(attribute->doc, attribute);
    if (attribute->owner_changed) attribute->owner_changed(attribute);
}

static DomAttr* dom_element_attribute_node_value(DomElement* element, const char* namespace_uri,
        const char* qualified_name, const char* local_name, StrView value) {
    const char* uri = namespace_uri ? namespace_uri : "";
    for (DomAttr* attribute = element->rare_ext ? element->rare_ext->attribute_nodes.get() : nullptr;
         attribute; attribute = attribute->attribute_next) {
        if (strcmp(attribute->namespace_uri, uri) == 0 && strcmp(attribute->local_name, local_name) == 0)
            return attribute;
    }
    if (!value.str) value.str = "";
    DomAttr* attribute = dom_attribute_node_create(element->doc, uri, qualified_name, value);
    if (attribute) dom_attribute_node_attach(element, attribute);
    return attribute;
}

DomAttr* dom_element_attribute_node(DomElement* element, const char* name) {
    if (!element || !name) return nullptr;
    char lower[128];
    const char* key = dom_element_attr_key(element, name, lower, sizeof(lower));
    StrView value = element->get_attribute_view(key);
    if (!value.str && !element->has_attribute(key)) return nullptr;
    const char* local = nullptr;
    const char* uri = dom_element_attribute_namespace_uri(element, key, &local);
    return dom_element_attribute_node_value(element, uri, key, local ? local : key, value);
}

DomAttr* dom_element_attribute_node_ns(DomElement* element,
        const char* namespace_uri, const char* local_name) {
    const char* qualified = dom_element_find_qualified_attribute(element, namespace_uri, local_name);
    if (!qualified) return nullptr;
    StrView value = {};
    value.str = dom_element_attribute_value_ns(element, namespace_uri, local_name, &value.length);
    return dom_element_attribute_node_value(element, namespace_uri, qualified, local_name, value);
}

static void dom_attribute_nodes_did_set(DomElement* element, const char* key, StrView value,
        const char* namespace_uri = nullptr) {
    for (DomAttr* attribute = element->rare_ext ? element->rare_ext->attribute_nodes.get() : nullptr;
         attribute; attribute = attribute->attribute_next) {
        if (strcmp(attribute->qualified_name, key) == 0 &&
            (!namespace_uri || strcmp(attribute->namespace_uri, namespace_uri) == 0))
            dom_attribute_node_set_value(attribute, value);
    }
}

static void dom_attribute_nodes_did_remove(DomElement* element, const char* key,
        const char* namespace_uri = nullptr) {
    for (DomAttr* attribute = element->rare_ext ? element->rare_ext->attribute_nodes.get() : nullptr; attribute;) {
        DomAttr* next = attribute->attribute_next;
        if (strcmp(attribute->qualified_name, key) == 0 &&
            (!namespace_uri || strcmp(attribute->namespace_uri, namespace_uri) == 0))
            dom_attribute_node_detach(attribute);
        attribute = next;
    }
}

struct DomAttributeValueEntry {
    const char* chars;
    size_t length;
    String* value;
};

using DomAttributeValues = TypedHashMap<DomAttributeValueEntry,
    HashMapLenStrMemberKeyOps<DomAttributeValueEntry,
        &DomAttributeValueEntry::chars, &DomAttributeValueEntry::length>>;

struct DomAttributeValueCache : DomDocumentResourceData {
    Input* input;
    DomAttributeValues values;
};

static void dom_attribute_values_destroy(DomDocumentResourceData* resource) {
    auto* cache = static_cast<DomAttributeValueCache*>(resource);
    cache->values.destroy();
    mem_free(cache);
}

String* dom_attribute_value(DomDocument* doc, MarkBuilder* builder, StrView value) {
    Input* input = builder ? doc->input : nullptr;
    DomAttributeValueCache* cache = nullptr;
    for (DomDocumentResource* resource = doc->resources; resource; resource = resource->next) {
        if (resource->destroy != dom_attribute_values_destroy) continue;
        auto* candidate = static_cast<DomAttributeValueCache*>(resource->data);
        if (candidate->input == input) { cache = candidate; break; }
    }
    if (!cache) {
        cache = static_cast<DomAttributeValueCache*>(
            mem_calloc(1, sizeof(DomAttributeValueCache), MEM_CAT_LAYOUT));
        if (!cache) return nullptr;
        cache->input = input;
        if (!cache->values.init(0) ||
            !dom_document_add_resource(doc, cache, dom_attribute_values_destroy)) {
            dom_attribute_values_destroy(cache);
            return nullptr;
        }
    }
    // attributes with the same prefix before U+0000 must have distinct cache keys.
    DomAttributeValueEntry key = {value.str, value.length, nullptr};
    if (const auto* found = cache->values.get(key)) return found->value;
    // reads borrow document text; published Mark fields need a distinct Input-owned copy.
    String* string = builder ? builder->createString(value.str, value.length)
        : dom_document_create_string(doc, value.str, value.length);
    if (!string) return nullptr;
    cache->values.set({string->chars, string->len, string});
    return cache->values.oom() ? nullptr : string;
}

static bool dom_element_store_attribute(DomElement* element, const char* key,
        StrView value, bool remove) {
    bool namespace_uri = is_namespace_uri_attribute(key);
    // internal namespace metadata is a URI consumed by C-string parsers.
    if (namespace_uri && value.str && memchr(value.str, 0, value.length)) return false;
    if (element->is_synthetic()) {
        if (namespace_uri) return remove ? clear_direct_namespace_uri(element)
            : set_direct_namespace_uri(element, value.str ? value.str : "");
        return remove ? dom_element_remove_synthetic_attribute(element, key)
            : dom_element_set_synthetic_attribute(element, key, value.str ? value : StrView{"", 0});
    }
    if (!element->doc) return false;
    Element* backing = dom_element_to_element(element);
    MarkEditor editor(element->doc, EDIT_MODE_INLINE);
    Item value_item = ItemNull;
    if (!remove && value.str) {
        String* stored = namespace_uri ? namespace_uri_intern(dom_name_pool(element->doc), value.str)
            : dom_attribute_value(element->doc, editor.builder(), value);
        if (!stored) return false;
        value_item.item = s2it(stored);
    }
    const ShapeEntry* field = markup_attribute_field((TypeMap*)backing->type, key);
    DomNamespacedAttribute* recorded = dom_first_recorded_attribute(element, key);
    bool resolved_key = (field && field->ns) ||
        ((element->doc->xml_document || ((TypeElmt*)backing->type)->ns) && recorded &&
         *recorded->namespace_uri && strcmp(recorded->namespace_uri, "http://www.w3.org/2000/xmlns/"));
    Item result;
    if (resolved_key) {
        Target* ns = field ? field->ns : nullptr;
        const char* local = field && field->name ? field->name->str : recorded->local_name.get();
        if (!remove && recorded) {
            const char* colon = strchr(key, ':');
            String* prefix = editor.builder()->createName(key, colon ? (size_t)(colon-key) : 0);
            ns = namespace_target(element->storage_pool(), dom_name_pool(element->storage_owner()), recorded->namespace_uri,
                prefix ? prefix->chars : "", ':');
            local = recorded->local_name;
            if (!ns) return false;
        }
        String* name = editor.builder()->createName(local,
            field && field->name && !recorded ? field->name->length : strlen(local));
        if (!name) return false;
        result = remove ? editor.attr_delete({.element = backing}, name, ns)
            : editor.attr_update({.element = backing}, name, ns, value_item);
    } else {
        result = remove ? editor.elmt_delete_attr({.element = backing}, key)
            : editor.elmt_update_attr({.element = backing}, key, value_item);
    }
    // inline editing preserves the embedded identity; ITEM_ERROR is not a backing pointer.
    if (get_type_id(result) != LMD_TYPE_ELEMENT || result.element != backing) {
        log_error("dom_element_store_attribute: inline edit failed or changed backing identity");
        return false;
    }
    // explicit legacy writes can update the Mark-backed metadata read by native adapters.
    if (namespace_uri) clear_direct_namespace_uri(element);
    return true;
}

static bool dom_element_sync_attribute_mirror(DomElement* element, const char* name) {
    DomNamespacedAttribute* first = dom_first_recorded_attribute(element, name);
    StrView value = first ? StrView{first->value.get(), first->value_length} : StrView{};
    return dom_element_store_attribute(element, name, value, !first);
}

static bool dom_element_set_attribute_value(DomElement* element, const char* name,
        StrView value, bool preserve_case, bool invalidate_style) {
    if (!dom_attribute_name_present(name) || !value.str) return false;
    char lower_name[128];
    const char* key = dom_element_attr_key(element, name, lower_name, sizeof(lower_name));
    if (preserve_case) key = name;
    DomNamespacedAttribute* recorded = dom_first_recorded_attribute(element, key);
    const char* uri = recorded ? recorded->namespace_uri.get() : "";
    StrView previous = element->get_attribute_view(key);
    bool same = previous.str && strview_eq(&previous, &value);
    if (!dom_element_store_attribute(element, key, value, false)) return false;
    if (!is_namespace_uri_attribute(key) && (recorded || element->has_recorded_attributes()) &&
        !dom_element_record_namespaced_attribute(element, uri, key, value)) return false;
    dom_attribute_nodes_did_set(element, key, value, uri);
    if (invalidate_style) {
        if (!*uri) dom_element_attribute_did_set(element, key, value, same, !previous.str);
        else { element->advance_style_version(); element->set_needs_style_recompute(true); }
    }
    return true;
}

bool DomElement::set_attribute(const char* name, const char* value, bool preserve_case) {
    return value && set_attribute(name, strview_from_cstr(value), preserve_case);
}

bool DomElement::set_attribute(const char* name, StrView value, bool preserve_case) {
    return dom_element_set_attribute_value(this, name, value, preserve_case, true);
}

bool dom_element_can_write_metadata(DomElement* element, const char* name) {
    return element && name && (!strncmp(name, "data-", 5) || !strncmp(name, "aria-", 5) ||
        (!strcmp(name, "inert") && element->has_attribute(name)));
}

bool dom_element_write_attribute_without_cascade(DomElement* element, const char* name, const char* value) {
    return value && dom_element_write_attribute_without_cascade(element, name, strview_from_cstr(value));
}

bool dom_element_write_attribute_without_cascade(DomElement* element, const char* name, StrView value) {
    return dom_element_set_attribute_value(element, name, value, false, false);
}

bool dom_element_set_namespace_identity(DomElement* element,
        const char* namespace_uri, const char* local_name) {
    const char* spelling = element ? element->tag_name() : nullptr;
    if (!spelling || !local_name || !element->storage_pool()) return false;
    bool same_tag = !strcmp(spelling, local_name);
    const char* suffix = !same_tag ? tag_local_suffix(spelling) : nullptr;
    bool same_suffix = suffix && !strcmp(suffix, local_name);
    if (!same_tag && !same_suffix) return false;
    if (!set_direct_namespace_uri(element, namespace_uri ? namespace_uri : "")) return false;
    element->set_flag(ELMT_FLAG_LOCAL_NAME_IS_TAG, same_tag);
    element->set_flag(ELMT_FLAG_LOCAL_NAME_IS_TAG_SUFFIX, same_suffix);
    return true;
}

DomAttributeIterator dom_element_attribute_iterator(DomElement* element) {
    DomAttributeIterator iterator = {};
    iterator.element = element;
    iterator.recorded = element && element->has_recorded_attributes();
    if (iterator.recorded) iterator.next = dom_element_namespaced_attributes(element);
    else if (element) iterator.names = element->attribute_names(&iterator.count);
    return iterator;
}

bool dom_element_next_attribute(DomAttributeIterator* iterator, DomAttributeView* attribute) {
    if (!iterator || !iterator->element || !attribute) return false;
    if (iterator->recorded) {
        while (iterator->next) {
            DomNamespacedAttribute* record = iterator->next;
            iterator->next = record->next;
            if (!record->active) continue;
            *attribute = {record->namespace_uri, record->qualified_name, record->local_name,
                record->value, record->value_length};
            return true;
        }
        return false;
    }
    while (iterator->names && iterator->index < iterator->count) {
        const char* name = iterator->names[iterator->index++];
        if (!name) continue;
        const char* local = name;
        const char* uri = dom_element_attribute_namespace_uri(iterator->element, name, &local);
        size_t length;
        const char* value = dom_element_stored_attribute(iterator->element, name, &length);
        *attribute = {uri ? uri : "", name, local, value, length};
        // partial metadata can override a legacy QName mirror before full recording.
        for (DomNamespacedAttribute* record = dom_element_namespaced_attributes(iterator->element); record; record = record->next) {
            if (record->active && !strcmp(record->qualified_name, name)) {
                attribute->value = record->value;
                attribute->value_length = record->value_length;
                break;
            }
        }
        return true;
    }
    return false;
}

bool dom_element_set_attribute_ns(DomElement* element,
        const char* namespace_uri, const char* qualified_name, const char* value, bool replace_name) {
    return dom_element_set_attribute_ns(element, namespace_uri, qualified_name,
        value ? strview_from_cstr(value) : StrView{}, replace_name);
}

bool dom_element_set_attribute_ns(DomElement* element,
        const char* namespace_uri, const char* qualified_name, StrView value, bool replace_name) {
    if (!qualified_name || !*qualified_name || !dom_element_record_all_attributes(element)) return false;
    const char* uri = namespace_uri ? namespace_uri : "";
    const char* colon = *uri ? strchr(qualified_name, ':') : nullptr;
    const char* local = colon ? colon + 1 : qualified_name;
    const char* existing = dom_element_find_qualified_attribute(element, uri, local);
    const char* name = existing && !replace_name ? existing : qualified_name;
    StrView previous = {};
    previous.str = dom_element_attribute_value_ns(element, uri, local, &previous.length);
    bool same = previous.str && value.str && strview_eq(&previous, &value);
    if (!dom_element_record_namespaced_attribute(element, uri, name, value)) return false;
    // a replaced Attr keeps its list position while the two QName mirrors are rebuilt independently.
    if (existing && strcmp(existing, name) && !dom_element_sync_attribute_mirror(element, existing)) return false;
    if (!dom_element_sync_attribute_mirror(element, name)) return false;
    if (!value.str) value.str = "";
    dom_attribute_nodes_did_set(element, name, value, uri);
    if (!*uri) dom_element_attribute_did_set(element, name, value, same, !previous.str);
    else { element->advance_style_version(); element->set_needs_style_recompute(true); }
    return true;
}

bool dom_element_remove_attribute_ns(DomElement* element,
        const char* namespace_uri, const char* local_name) {
    if (!local_name || !dom_element_record_all_attributes(element)) return false;
    const char* uri = namespace_uri ? namespace_uri : "";
    const char* name = dom_element_find_qualified_attribute(element, uri, local_name);
    if (!name) return false;
    dom_element_remove_namespaced_attribute(element, uri, local_name);
    dom_attribute_nodes_did_remove(element, name, uri);
    if (!dom_element_sync_attribute_mirror(element, name)) return false;
    if (!*uri) dom_element_attribute_did_remove(element, name);
    else { element->advance_style_version(); element->set_needs_style_recompute(true); }
    return true;
}

bool DomElement::set_attribute(NameId name_id, const char* value) {
    StrView name = well_known_name_view(name_id);
    // DOM storage still accepts bytes, but generated callers must preserve the
    // NameId until this single backing-map boundary.
    return name.str ? set_attribute(name.str, value) : false;
}

const char* DomElement::local_name() const {
    const char* spelling = tag_name();
    if (!spelling) return "";
    if (flag(ELMT_FLAG_LOCAL_NAME_IS_TAG)) return spelling;
    const char* suffix = tag_local_suffix(spelling);
    if (!suffix) return spelling;
    if (flag(ELMT_FLAG_LOCAL_NAME_IS_TAG_SUFFIX)) return suffix;
    // a colon in an HTML local name is literal unless a namespace factory recorded a qualified name.
    bool literal_html = doc && !doc->xml_document && doc->page_kind == DOM_PAGE_KIND_HTML &&
        !dom_element_stored_attribute(const_cast<DomElement*>(this), "__lambda_ns_uri");
    return literal_html ? spelling : suffix;
}

const char* DomElement::get_attribute(const char* name, size_t* value_length) {
    DomElement* element = this;
    if (!dom_attribute_name_present(name)) {
        if (value_length) *value_length = 0;
        return nullptr;
    }

    // HTML5 stores attribute names lowercased and CSS attr() may pass
    // mixed case, so the lookup is case-insensitive unless the name is
    // stored exactly as asked (foreign content keeps its case).
    char lower_name[128];
    const char* key = dom_element_attr_key(element, name, lower_name, sizeof(lower_name));

    // namespace resolution reads stored keys directly, avoiding recursive case normalization.
    return dom_element_stored_attribute(element, key, value_length);
}

const char* DomElement::get_attribute(NameId name_id) {
    StrView name = well_known_name_view(name_id);
    return name.str ? get_attribute(name.str) : nullptr;
}

bool DomElement::remove_attribute(const char* name) {
    DomElement* element = this;
    if (!dom_attribute_name_present(name)) {
        return false;
    }

    // HTML5: attribute names are case-insensitive (foreign content keeps case)
    char lower_name[128];
    const char* key = dom_element_attr_key(element, name, lower_name, sizeof(lower_name));

    if (element->has_recorded_attributes() && !is_namespace_uri_attribute(key)) {
        DomNamespacedAttribute* recorded = dom_first_recorded_attribute(element, key);
        if (recorded) return dom_element_remove_attribute_ns(element, recorded->namespace_uri, recorded->local_name);
    }

    if (!dom_element_store_attribute(element, key, {}, true)) return false;
    dom_attribute_nodes_did_remove(element, key);
    dom_element_attribute_did_remove(element, key);
    return true;
}

bool DomElement::remove_attribute(NameId name_id) {
    StrView name = well_known_name_view(name_id);
    return name.str ? remove_attribute(name.str) : false;
}

bool DomElement::has_attribute(const char* name) {
    DomElement* element = this;
    if (!dom_attribute_name_present(name)) {
        return false;
    }

    // HTML5: attribute names are case-insensitive (foreign content keeps case)
    char lower_name[128];
    const char* key = dom_element_attr_key(element, name, lower_name, sizeof(lower_name));

    if (element->is_synthetic() && is_namespace_uri_attribute(key))
        return direct_namespace_uri(element) != nullptr;
    if (element->has_recorded_attributes())
        return dom_first_recorded_attribute(element, key) != nullptr;
    if (!element->is_synthetic())
        return markup_attribute_field((TypeMap*)dom_element_to_element(element)->type, key) != nullptr;
    return dom_element_find_synthetic_attribute(element, key) >= 0;
}

bool DomElement::has_attribute(NameId name_id) {
    StrView name = well_known_name_view(name_id);
    return name.str && has_attribute(name.str);
}

const char** DomElement::attribute_names(int* count) {
    DomElement* element = this;
    if (!count) {
        if (count) *count = 0;
        return nullptr;
    }

    *count = 0;
    if (element->has_recorded_attributes()) {
        DomAttributeCache* ext = element->attribute_cache();
        int size = 0;
        for (DomNamespacedAttribute* attr = ext->namespaced_attributes; attr; attr = attr->next)
            if (attr->active) size++;
        if (!size) return nullptr;
        if (!lam::pool_grow_array(element->storage_pool(), &ext->attribute_names_cache,
                &ext->attribute_names_capacity, size, 16)) return nullptr;
        for (DomNamespacedAttribute* attr = ext->namespaced_attributes; attr; attr = attr->next)
            if (attr->active) ext->attribute_names_cache[(*count)++] = attr->qualified_name;
        return ext->attribute_names_cache;
    }

    if (element->is_synthetic()) {
        DomAttributeCache* data = element->attribute_cache();
        int attr_count = data ? data->synthetic_attribute_count : 0;
        if (attr_count == 0) return nullptr;
        if (!lam::pool_grow_array(element->storage_pool(),
                &data->attribute_names_cache,
                &data->attribute_names_capacity, attr_count, 16)) {
            return nullptr;
        }
        for (int i = 0; i < attr_count; i++) {
            data->attribute_names_cache[i] = data->synthetic_attributes[i].name;
        }
        *count = attr_count;
        return data->attribute_names_cache;
    }

    Element* backing = dom_element_to_element(element);
    ElementReader reader(backing);
    int attr_count = reader.attrCount();
    if (attr_count == 0) return nullptr;

    DomAttributeCache* data = element->ensure_attribute_cache();
    if (!data) return nullptr;
    if (!lam::pool_grow_array(element->storage_pool(),
            &data->attribute_names_cache, &data->attribute_names_capacity,
            attr_count, 16)) return nullptr;
    const char** names = data->attribute_names_cache;

    // Iterate through shape to collect names
    const TypeElmt* type = (const TypeElmt*)backing->type;
    if (!type || !type->shape) {
        *count = 0;
        return nullptr;
    }

    const ShapeEntry* field = type->shape;
    int index = 0;

    while (field && index < attr_count) {
        if (field->name && field->name->str) {
            names[index++] = namespace_name_spelling(element->storage_pool(), field->ns, *field->name, ':');
        }
        field = typemap_next_field(type, field);
    }

    *count = index;
    return names;
}

// ============================================================================
// Class Management
// ============================================================================

static bool dom_element_add_cached_class(DomElement* element, const char* class_name) {
    StrView name = strview_from_cstr(class_name);
    if (dom_class_list_index(element->classes.get(), name) >= 0) return true;

    int count = element->class_count();
    if (count == INT_MAX) return false;
    Pool* pool = element->storage_pool();
    DomClassList* new_classes = DomClassList::allocate(pool, count + 1);
    if (!new_classes) return false;

    const char* class_copy = pool_dup_n(pool, name.str, name.length);
    if (!class_copy) {
        pool_free(pool, new_classes);
        return false;
    }

    // transfer existing strings to the new list without copying them.
    if (count) {
        memcpy(new_classes->class_names, element->class_names(), count * sizeof(const char*));
    }
    new_classes->class_names[count] = class_copy;
    new_classes->class_count = count + 1;
    lam::free_owned(pool, element->classes);
    element->classes = lam::own(new_classes);
    return true;
}

static bool dom_element_remove_cached_class(DomElement* element, const char* class_name) {
    if (!class_name) return false;
    DomClassList* classes = element->classes.get();
    int index = dom_class_list_index(classes, strview_from_cstr(class_name));
    if (index < 0) return false;

    Pool* pool = element->storage_pool();
    pool_free(pool, (void*)classes->class_names[index]);
    int count = --classes->class_count;
    if (index < count) {
        memmove(&classes->class_names[index], &classes->class_names[index + 1],
                (count - index) * sizeof(const char*));
    }
    if (!count) lam::free_owned(pool, element->classes);
    return true;
}

static bool dom_element_sync_class_attribute(DomElement* element) {
    if (!element || element->is_synthetic() || !element->doc) {
        return true;
    }

    StrBuf* serialized = strbuf_new();
    if (!serialized) {
        return false;
    }
    for (int i = 0; i < element->class_count(); i++) {
        if (i > 0) {
            strbuf_append_char(serialized, ' ');
        }
        strbuf_append_str(serialized, element->class_names()[i]);
    }

    // DOMTokenList mutates the content attribute; keeping only the selector cache
    // made classList and getAttribute()/native automation observe different DOMs.
    bool updated = element->set_attribute("class", serialized->str);
    strbuf_free(serialized);
    return updated;
}

bool DomElement::add_class(const char* class_name) {
    DomElement* element = this;
    if (!class_name) {
        return false;
    }
    if (has_class(class_name)) {
        return true;
    }
    if (!dom_element_add_cached_class(element, class_name)) {
        return false;
    }
    return dom_element_sync_class_attribute(element);
}

bool DomElement::remove_class(const char* class_name) {
    DomElement* element = this;
    if (!dom_element_remove_cached_class(element, class_name)) {
        return false;
    }
    return dom_element_sync_class_attribute(element);
}

bool DomElement::has_class(const char* class_name) const {
    return class_name && class_name[0] != '\0' &&
        dom_class_list_index(classes.get(), strview_from_cstr(class_name)) >= 0;
}

bool DomElement::toggle_class(const char* class_name) {
    if (!class_name) {
        return false;
    }

    if (has_class(class_name)) {
        remove_class(class_name);
        return false;
    } else {
        add_class(class_name);
        return true;
    }
}

// ============================================================================
// Inline Style Support
// ============================================================================

/**
 * Parse and apply inline style attribute to an element
 * Format: "property: value; property: value;"
 * Inline styles have specificity (1,0,0,0) - highest non-!important specificity
 */
const char* dom_inline_style_declaration_end(const char* text) {
    if (!text) return nullptr;
    char quote = 0;
    int parens = 0;
    int brackets = 0;
    int braces = 0;
    const char* p = text;
    for (; *p; p++) {
        if (quote) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == quote) quote = 0;
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) p++;
            if (!*p) return p;
            p++;
            continue;
        }
        if (*p == '\\' && p[1]) { p++; continue; }
        if (*p == '\'' || *p == '"') { quote = *p; continue; }
        if (*p == '(') parens++;
        else if (*p == ')' && parens > 0) parens--;
        else if (*p == '[') brackets++;
        else if (*p == ']' && brackets > 0) brackets--;
        else if (*p == '{') braces++;
        else if (*p == '}' && braces > 0) braces--;
        else if (*p == ';' && parens == 0 && brackets == 0 && braces == 0) return p;
    }
    return p;
}

bool dom_element_uses_quirks_css(const DomElement* element) {
    return element && element->doc &&
        is_quirks_mode((HtmlVersion)element->doc->html_version);
}

static bool dom_element_apply_transient_custom(DomElement* element, CssDeclaration* owned,
                                               const void* effect, bool* changed) {
    if (!dom_element_apply_declaration(element, owned)) {
        css_declaration_destroy_owned(owned, element->storage_pool());
        return false;
    }
    element->css_variables()->animation_owner = effect;
    dom_element_clear_custom_properties(element, effect ? CSS_CUSTOM_ANIMATION : CSS_CUSTOM_PRESENTATION,
        owned->property_name, owned, effect);
    element->set_styles_resolved(false);
    if (changed) *changed = true;
    return true;
}

bool dom_element_set_animation_custom_property(DomElement* element,
    const CssDeclaration* sample, const void* effect, bool* changed) {
    if (changed) *changed = false;
    if (!element || !element->doc || !sample || !effect) return false;
    for (const CssCustomProp* prop = element->css_variables(); prop; prop = prop->next) {
        if (dom_element_custom_property_selected(prop, CSS_CUSTOM_ANIMATION, sample->property_name, effect) &&
            prop->value_text && sample->value_text && prop->value_text_len == sample->value_text_len &&
            memcmp(prop->value_text, sample->value_text, sample->value_text_len) == 0) return true;
    }
    CssDeclaration* owned = css_declaration_clone_owned(sample, {}, CSS_ORIGIN_ANIMATION, element->storage_pool());
    if (!owned) return false;
    owned->presentation_value = true;
    return dom_element_apply_transient_custom(element, owned, effect, changed);
}

bool dom_element_clear_animation_custom_properties(DomElement* element, const void* effect, const char* name) {
    bool changed = effect && dom_element_clear_custom_properties(element, CSS_CUSTOM_ANIMATION, name, nullptr, effect);
    if (changed) {
        element->advance_style_version();
        element->set_needs_style_recompute(true);
        element->set_styles_resolved(false);
    }
    return changed;
}

bool dom_element_set_presentation_style(DomElement* element, const char* property,
                                        const char* value, bool* changed) {
    if (changed) *changed = false;
#ifdef LAMBDA_NO_CSS_INPUT
    return false;
#else
    if (!element || !element->doc || !property || !value) return false;
    CssPropertyCode code = css_property_canonical_code(css_property_code_from_name(property));
    bool custom = property[0] == '-' && property[1] == '-' && property[2];
    if (!custom && (code <= 0 || code >= CSS_PROPERTY_CUSTOM)) return false;
    CssDeclaration* old = nullptr;
    if (custom) {
        for (CssCustomProp* prop = element->css_variables(); prop; prop = prop->next) {
            if (dom_element_custom_property_selected(prop, CSS_CUSTOM_PRESENTATION, property)) {
                old = prop->declaration;
                break;
            }
        }
    } else old = style_tree_get_presentation_declaration(element->specified_style, code);
    if (old && old->value_text && old->value_text_len == strlen(value) &&
        memcmp(old->value_text, value, old->value_text_len) == 0) return true;
    Pool* scratch = mem_pool_create((MemContext*)element->doc->services.mem_ctx,
        MEM_ROLE_CSS, "css.presentation.parse");
    if (!scratch) return false;
    CssDeclaration* parsed = css_parse_property_declaration(property, strlen(property),
        value, strlen(value), scratch);
    bool accepted = parsed && parsed->property_code == code && !parsed->important &&
        (custom || css_property_validate_value(code, parsed->value)) &&
        css_declaration_can_clone_owned(parsed);
    CssDeclaration* owned = accepted ? css_declaration_clone_owned(parsed, {},
        CSS_ORIGIN_ANIMATION, element->storage_pool()) : nullptr;
    mem_pool_destroy(scratch);
    if (!owned) return false;
    if (!style_epoch_ensure_owned(element)) {
        css_declaration_destroy_owned(owned, element->storage_pool());
        return false;
    }
    owned->presentation_value = true;
    if (custom) {
        // Custom samples share normal var() cascade/inheritance and retain
        // authored fallbacks across recascade, replacement and clear.
        return dom_element_apply_transient_custom(element, owned, nullptr, changed);
    }
    // A sample replaces its own layer without discarding authored fallbacks.
    style_tree_remove_presentation_declarations(element->specified_style, code);
    if (!style_tree_apply_declaration(element->specified_style, owned)) {
        css_declaration_destroy_owned(owned, element->storage_pool());
        return false;
    }
    element->advance_style_version();
    element->set_needs_style_recompute(true);
    element->set_styles_resolved(false);
    if (changed) *changed = true;
    return true;
#endif
}

bool dom_element_clear_presentation_style(DomElement* element) {
    if (!element || !element->specified_style || element->specified_style_shared()) return false;
    bool changed = style_tree_remove_presentation_declarations(element->specified_style,
        CSS_PROPERTY_UNKNOWN);
    changed = dom_element_clear_custom_properties(element, CSS_CUSTOM_PRESENTATION) || changed;
    if (changed) {
        element->advance_style_version();
        element->set_needs_style_recompute(true);
        element->set_styles_resolved(false);
    }
    return changed;
}

#ifndef LAMBDA_NO_CSS_INPUT
static bool dom_element_apply_inline_declaration(DomElement* element, const CssDeclaration* parsed) {
    CssDeclaration* declaration = css_declaration_snapshot(parsed, element->storage_pool());
    if (!declaration) return false;
    declaration->origin = CSS_ORIGIN_AUTHOR;
    declaration->specificity = {1, 0, 0, 0, declaration->important};
    bool applied = dom_element_apply_declaration(element, declaration);
    if (!applied && declaration->tree_owned_record)
        css_declaration_destroy_owned(declaration, element->storage_pool());
    return applied;
}
#endif

int dom_element_apply_inline_style(DomElement* element, const char* style_text) {
    return style_text ? dom_element_apply_inline_style(element, strview_from_cstr(style_text)) : 0;
}

int dom_element_apply_inline_style(DomElement* element, StrView style_text) {
#ifdef LAMBDA_NO_CSS_INPUT
    // reduced profiles retain the raw HTML style attribute without CSS parsing.
    (void)element;
    (void)style_text;
    return 0;
#else
    if (!element || !style_text.str || !element->doc) {
        return 0;
    }

    int applied_count = 0;
    if (CssRule* authored = dom_element_inline_declaration_block(element)) {
        for (size_t i = 0; i < authored->data.style_rule.declaration_count; i++)
            applied_count += dom_element_apply_inline_declaration(element,
                authored->data.style_rule.declarations[i]);
        return applied_count;
    }
    Pool* parse_pool = mem_pool_create((MemContext*)element->doc->services.mem_ctx,
        MEM_ROLE_CSS, "css.inline.parse");
    if (!parse_pool) return 0;

    size_t count = 0;
    CssDeclaration** declarations = css_parse_declaration_list_text_mode(style_text.str,
        style_text.length, parse_pool, &count, dom_element_uses_quirks_css(element));
    for (size_t i = 0; i < count; i++)
        applied_count += dom_element_apply_inline_declaration(element, declarations[i]);

    mem_pool_destroy(parse_pool);
    return applied_count;
#endif
}

/**
 * Get inline style text from an element
 * Returns the style attribute value or NULL if none
 */
const char* dom_element_get_inline_style(DomElement* element) {
    if (!element) {
        return NULL;
    }

    return element->get_attribute("style");
}

/**
 * Remove inline styles from an element
 * Removes all declarations with inline_style specificity
 */
bool dom_element_remove_inline_styles(DomElement* element) {
    if (!element) {
        return false;
    }

    bool removed_attr = element->remove_attribute("style");
    bool removed_decl = dom_element_clear_inline_style_declarations(element);

    if (removed_decl) {
        element->advance_style_version();
        element->set_needs_style_recompute(true);
        element->set_styles_resolved(false);
    }

    return removed_attr || removed_decl;
}

static StrView css_custom_property_key(const char* name, size_t length = (size_t)-1) {
    if (!name) return strview_init(nullptr, 0);
    StrView key = strview_init(name, length == (size_t)-1 ? strlen(name) : length);
    if (key.length >= 2 && key.str[0] == '-' && key.str[1] == '-') {
        key.str += 2;
        key.length -= 2;
    }
    return key;
}

static int css_custom_property_key_compare(StrView a, StrView b) {
    size_t length = a.length < b.length ? a.length : b.length;
    int order = length ? memcmp(a.str, b.str, length) : 0;
    return order ? order : a.length < b.length ? -1 : a.length > b.length ? 1 : 0;
}

static int css_custom_property_index_compare(const void* first, const void* second) {
    const auto* a = (const CssCustomPropertyIndexEntry*)first;
    const auto* b = (const CssCustomPropertyIndexEntry*)second;
    int order = css_custom_property_key_compare(a->name, b->name);
    // retain list order for equal cascade priorities and legacy declaration-less entries.
    return order ? order : a->order < b->order ? -1 : a->order > b->order ? 1 : 0;
}

static CssCustomPropertyIndex* css_custom_property_index(DomElement* element) {
    CssCustomProp* variables = element->css_variables();
    if (!variables || !variables->next || !element->doc) return nullptr;
    DomStyleRareExt* ext = element->rare_ext;
    CssCustomPropertyIndex* index = ext->custom_property_index;
    if (index && index->source == variables) return index;
    dom_element_invalidate_custom_property_index(element);
    size_t count = 0;
    for (CssCustomProp* entry = variables; entry; entry = entry->next) count++;
    auto* entries = (CssCustomPropertyIndexEntry*)pool_alloc(element->storage_pool(),
        count * sizeof(CssCustomPropertyIndexEntry));
    index = (CssCustomPropertyIndex*)pool_calloc(element->storage_pool(), sizeof(CssCustomPropertyIndex));
    if (!entries || !index) {
        pool_free(element->storage_pool(), entries);
        pool_free(element->storage_pool(), index);
        return nullptr;
    }
    size_t order = 0;
    for (CssCustomProp* entry = variables; entry; entry = entry->next) {
        StrView name = entry->declaration ? css_declaration_name(entry->declaration)
            : strview_from_cstr(entry->name);
        entries[order] = {css_custom_property_key(name.str, name.length), entry, order};
        order++;
    }
    qsort(entries, count, sizeof(CssCustomPropertyIndexEntry), css_custom_property_index_compare);
    index->source = lam::up(variables);
    index->entries = lam::own_arr(entries);
    index->count = count;
    ext->custom_property_index = lam::own(index);
    return index;
}

static CssCustomProp* css_custom_property_winner(CssCustomProp* variables,
    const char* name, const CssDeclaration* ceiling = nullptr,
    const CssRollbackFilter* filters = nullptr, size_t name_length = (size_t)-1,
    bool exclude_animations = false, const CssCustomPropertyIndex* index = nullptr) {
    StrView key = css_custom_property_key(name, name_length);
    size_t position = 0;
    if (index) {
        size_t end = index->count;
        while (position < end) {
            size_t middle = position + (end - position) / 2;
            if (css_custom_property_key_compare(index->entries[middle].name, key) < 0)
                position = middle + 1;
            else end = middle;
        }
    }
    CssCustomProp* winner = nullptr;
    for (CssCustomProp* variable = variables; index ? position < index->count : variable != nullptr;
         index ? (void)position++ : (void)(variable = variable->next)) {
        if (index) {
            const CssCustomPropertyIndexEntry& entry = index->entries[position];
            if (css_custom_property_key_compare(entry.name, key)) break;
            variable = entry.property;
        }
        if (exclude_animations && variable->animation_owner) continue;
        if (!index) {
            StrView stored = variable->declaration ? css_declaration_name(variable->declaration)
                : strview_from_cstr(variable->name);
            if (css_custom_property_key_compare(css_custom_property_key(stored.str, stored.length), key)) continue;
        }
        if (variable->declaration &&
            !css_declaration_cascade_eligible(variable->declaration, ceiling, filters)) continue;
        if (!winner || !winner->declaration || !variable->declaration ||
            css_declaration_cascade_compare(variable->declaration, winner->declaration) > 0) {
            winner = variable;
        }
    }
    if (winner && css_declaration_is_rollback(winner->declaration)) {
        CssRollbackFilter filter = {winner->declaration, filters};
        return css_custom_property_winner(variables, name, winner->declaration, &filter, name_length, exclude_animations, index);
    }
    return winner;
}

// typed computation and authored serialization use the same rollback winner.
const CssCustomProp* dom_element_lookup_own_custom_property_entry(DomElement* element,
    const char* name, size_t name_length, bool exclude_animations) {
    return element && name ? css_custom_property_winner(element->css_variables(),
        name, nullptr, nullptr, name_length, exclude_animations, css_custom_property_index(element)) : nullptr;
}

const CssValue* dom_element_lookup_own_custom_property(DomElement* element, const char* name,
    size_t name_length, StrView* token_text) {
    const CssCustomProp* winner = dom_element_lookup_own_custom_property_entry(element, name, name_length);
    if (token_text) *token_text = winner
        ? strview_init(winner->value_text, winner->value_text_len) : strview_init(nullptr, 0);
    return winner ? winner->value : nullptr;
}

// return the declaration owner so inherited references use its computed environment.
const CssValue* dom_element_lookup_custom_property(DomElement* element,
                                                  const char* var_name,
                                                  DomElement** owner) {
    if (owner) *owner = nullptr;
    if (!element || !var_name) return nullptr;
    while (element) {
        // Check if this element has CSS variables
        if (element->css_variables()) {
            const CssCustomProp* winner = dom_element_lookup_own_custom_property_entry(element, var_name);
            if (winner) {
                CssEnum keyword = winner->value && winner->value->type == CSS_VALUE_TYPE_KEYWORD
                    ? winner->value->data.keyword : CSS_VALUE_NONE;
                if (keyword == CSS_VALUE_INITIAL) return nullptr;
                if (keyword == CSS_VALUE_INHERIT || keyword == CSS_VALUE_UNSET) {
                    element = dom_parent_element(element);
                    continue;
                }
                if (owner) *owner = element;
                return winner->value;
            }
        }
        element = dom_parent_element(element);
    }
    return nullptr;
}

bool css_custom_property_name_matches(const char* stored_name,
    const char* lookup_name, size_t stored_length, size_t lookup_length) {
    if (!stored_name || !lookup_name) return false;
    StrView stored = css_custom_property_key(stored_name, stored_length);
    StrView lookup = css_custom_property_key(lookup_name, lookup_length);
    return strview_eq(&stored, &lookup);
}

// ============================================================================
// Style Management
// ============================================================================

bool dom_element_apply_declaration(DomElement* element, CssDeclaration* declaration) {
    if (!element || !declaration) {
        return false;
    }

    if (!style_epoch_ensure_owned(element)) return false;
    g_apply_decl_count++;

    // Check if this is a custom property (CSS variable)
    if (declaration->property_name &&
        declaration->property_name[0] == '-' &&
        declaration->property_name[1] == '-') {

        // Custom property - store in linked list
        log_info("[CSS] Storing custom property: %s", declaration->property_name);

        CssCustomProp* prop = element->prepend_css_variable(declaration->property_name);
        if (!prop) {
            log_error("[CSS] Failed to allocate CssCustomProp");
            return false;
        }

        prop->value = lam::up(declaration->value);
        prop->value_text = lam::up(declaration->value_text);
        prop->value_text_len = declaration->value_text_len;
        prop->declaration = lam::up(declaration);

        // Increment style version to invalidate caches
        element->advance_style_version();
        element->set_needs_style_recompute(true);

        return true;
    }

    // Validate the property value before applying
    if (!css_property_validate_value_mode(declaration->property_code,
                                          declaration->value,
                                          dom_element_uses_quirks_css(element))) {
        return false;
    }

    // Apply to specified style tree
    StyleNode* node = style_tree_apply_declaration(element->specified_style, declaration);
    if (!node) {
        return false;
    }

    // Increment style version to invalidate caches
    element->advance_style_version();
    element->set_needs_style_recompute(true);

    return true;
}

int dom_element_apply_rule(DomElement* element, CssRule* rule, CssSpecificity specificity,
                            CssCascadeScope scope) {
    if (!element || !rule) {
        return 0;
    }

    if (style_epoch_record_rule(element, rule, specificity, scope)) {
        return (int)rule->data.style_rule.declaration_count;
    }

    int applied_count = 0;

    // Apply each declaration from the rule
    if ((rule->type == CSS_RULE_STYLE ||
         rule->type == CSS_RULE_NESTED_DECLARATIONS) &&
        rule->data.style_rule.declarations) {
        for (size_t i = 0; i < rule->data.style_rule.declaration_count; i++) {
            CssDeclaration* decl = rule->data.style_rule.declarations[i];
            if (decl) {
                CssDeclaration* element_decl = css_declaration_clone_for_cascade(
                    decl, specificity, rule->origin, element->storage_pool());
                if (element_decl) element_decl->scope = scope;
                if (element_decl && dom_element_apply_declaration(element, element_decl)) {
                    applied_count++;
                } else if (element_decl) {
                    // rejected cascade copies never enter an owned style tree
                    css_declaration_destroy_owned(element_decl,
                        element->storage_pool());
                }
            }
        }
    }

    return applied_count;
}

CssDeclaration* dom_element_get_specified_value(DomElement* element, CssPropertyCode property_code) {
    if (!element || !element->specified_style) {
        return NULL;
    }

    return style_tree_get_declaration(element->specified_style, property_code);
}

bool dom_element_remove_property(DomElement* element, CssPropertyCode property_code) {
    if (!element || !element->specified_style) {
        return false;
    }

    if (!style_epoch_ensure_owned(element)) return false;
    bool removed = style_tree_remove_property(element->specified_style, property_code);

    if (removed) {
        element->advance_style_version();
        element->set_needs_style_recompute(true);
    }

    return removed;
}

bool dom_element_clear_pseudo_styles(DomElement* element) {
    if (!element) return false;
    CssSelectionStyle* selection = style_epoch_selection_style(element, false);
    bool cleared = selection &&
        (selection->color.source || selection->background_color.source);
    cleared |= element->shared_pseudo_reset_slots != 0;
    element->shared_pseudo_reset_slots = 0;
    style_epoch_selection_clear_element(element);
    PseudoStyle* group = element->pseudo_style_group();
    if (!group) return cleared;
    for (auto& slot : group->styles) {
        StyleTree* style = slot;
        if (!style) continue;
        StyleTree* replacement = style_tree_create(element->storage_pool());
        if (!replacement) {
            // Preserve the old in-place reset only when publication of a new
            // tree fails; generated boxes must still see valid declarations.
            style_tree_clear(style);
            cleared = true;
            continue;
        }
        slot = lam::own(replacement);
        // Retained generated boxes still borrow `style`.  Its declaration graph
        // becomes reclaimable as each box rebinds or leaves the view tree.
        style_tree_retire_borrow_source(style);
        cleared = true;
    }
    return cleared;
}

// ============================================================================
// Pseudo-Element Style Management (::before, ::after)
// ============================================================================

static int dom_element_apply_selection_rule(DomElement* element, CssRule* rule,
                                            CssSpecificity specificity, CssCascadeScope scope) {
    if (!element || !rule || rule->type != CSS_RULE_STYLE) return 0;
    int applied_count = 0;
    for (size_t i = 0; i < rule->data.style_rule.declaration_count; i++) {
        CssDeclaration* declaration = rule->data.style_rule.declarations[i];
        if (!declaration || !declaration->value ||
            !css_property_validate_value(declaration->property_code,
                                         declaration->value)) continue;
        CssSelectionCascadeValue* target = nullptr;
        CssSelectionStyle* selection = nullptr;
        if (declaration->property_code == CSS_PROPERTY_COLOR) {
            selection = style_epoch_selection_style(element, true);
            target = selection ? &selection->color : nullptr;
        } else if (declaration->property_code == CSS_PROPERTY_BACKGROUND_COLOR ||
                   declaration->property_code == CSS_PROPERTY_BACKGROUND) {
            selection = style_epoch_selection_style(element, true);
            target = selection ? &selection->background_color : nullptr;
        }
        if (!target) continue;
        // The stylesheet owns the value; this element retains only the
        // cascade metadata needed to select its highlight paint colors.
        CssDeclaration candidate = *declaration;
        candidate.specificity = specificity;
        candidate.specificity.important = declaration->important;
        candidate.origin = rule->origin;
        candidate.scope = scope;
        CssDeclaration previous = {};
        if (target->source) {
            previous = *target->source;
            previous.specificity = target->specificity;
            previous.origin = target->origin;
            previous.scope = target->scope;
        }
        if (!target->source ||
            css_declaration_cascade_compare(&candidate, &previous) >= 0) {
            target->source = lam::up(declaration);
            target->specificity = candidate.specificity;
            target->origin = candidate.origin;
            target->scope = scope;
            applied_count++;
        }
    }
    if (applied_count) {
        element->advance_style_version();
        element->set_needs_style_recompute(true);
    }
    return applied_count;
}

// the style slot and selector name of a cascaded pseudo-element (selection keeps its own store)
static bool dom_pseudo_style_kind(int pseudo_element, PseudoStyleKind* kind, const char** name) {
    static const struct { int pseudo; PseudoStyleKind kind; const char* name; } slots[] = {
        {PSEUDO_ELEMENT_BEFORE, PSEUDO_STYLE_BEFORE, "::before"},
        {PSEUDO_ELEMENT_AFTER, PSEUDO_STYLE_AFTER, "::after"},
        {PSEUDO_ELEMENT_FIRST_LINE, PSEUDO_STYLE_FIRST_LINE, "::first-line"},
        {PSEUDO_ELEMENT_FIRST_LETTER, PSEUDO_STYLE_FIRST_LETTER, "::first-letter"},
        {PSEUDO_ELEMENT_MARKER, PSEUDO_STYLE_MARKER, "::marker"},
        {PSEUDO_ELEMENT_PLACEHOLDER, PSEUDO_STYLE_PLACEHOLDER, "::placeholder"},
        {PSEUDO_ELEMENT_BACKDROP, PSEUDO_STYLE_BACKDROP, "::backdrop"},
        {PSEUDO_ELEMENT_FILE_SELECTOR_BUTTON, PSEUDO_STYLE_FILE_SELECTOR_BUTTON, "::file-selector-button"},
        {PSEUDO_ELEMENT_FOOTNOTE_CALL, PSEUDO_STYLE_FOOTNOTE_CALL, "::footnote-call"},
        {PSEUDO_ELEMENT_FOOTNOTE_MARKER, PSEUDO_STYLE_FOOTNOTE_MARKER, "::footnote-marker"},
    };
    for (const auto& slot : slots) {
        if (slot.pseudo != pseudo_element) continue;
        *kind = slot.kind;
        if (name) *name = slot.name;
        return true;
    }
    return false;
}

static bool is_universal_pseudo_reset(const CssSelector* selector, PseudoStyleKind kind) {
    if (!selector || selector->compound_selector_count != 1 || kind > PSEUDO_STYLE_AFTER)
        return false;
    const CssCompoundSelector* compound = selector->compound_selectors[0];
    if (!compound || !compound->simple_selector_count || compound->simple_selector_count > 2)
        return false;
    CssSelectorType pseudo = kind == PSEUDO_STYLE_BEFORE
        ? CSS_SELECTOR_PSEUDO_ELEMENT_BEFORE : CSS_SELECTOR_PSEUDO_ELEMENT_AFTER;
    const CssSimpleSelector* last = compound->simple_selectors[compound->simple_selector_count - 1];
    if (!last || last->type != pseudo) return false;
    const CssSimpleSelector* first = compound->simple_selectors[0];
    return first == last || (first && first->type == CSS_SELECTOR_TYPE_UNIVERSAL);
}

static const CssDeclaration* pseudo_reset_declaration(const CssRule* rule) {
    if (rule->type != CSS_RULE_STYLE || !rule->data.style_rule.declarations) return nullptr;
    const CssDeclaration* reset = nullptr;
    for (size_t i = 0; i < rule->data.style_rule.declaration_count; i++) {
        const CssDeclaration* declaration = rule->data.style_rule.declarations[i];
        if (!declaration || !declaration->valid ||
            declaration->property_code != CSS_PROPERTY_BOX_SIZING || !declaration->value ||
            declaration->value->type != CSS_VALUE_TYPE_KEYWORD ||
            declaration->presentation_value || declaration->pending_identity_shorthand) return nullptr;
        CssEnum keyword = declaration->value->data.keyword;
        if (keyword != CSS_VALUE_CONTENT_BOX && keyword != CSS_VALUE_BORDER_BOX) return nullptr;
        // identical prefixed declarations leave the last spelling at the same cascade rank.
        if (reset && (reset->value->data.keyword != keyword || reset->important != declaration->important ||
                      reset->layer_order != declaration->layer_order)) return nullptr;
        reset = declaration;
    }
    return reset;
}

static bool pseudo_reset_equal(const CssDeclaration* a, const CssDeclaration* b) {
    if (a->value->data.keyword != b->value->data.keyword || a->name_id != b->name_id ||
        a->origin != b->origin || a->important != b->important ||
        css_declaration_cascade_compare(a, b) != 0 || a->source_line != b->source_line) return false;
    StrView a_name = css_declaration_name(a), b_name = css_declaration_name(b);
    if (!strview_eq(&a_name, &b_name) || a->value_text_len != b->value_text_len) return false;
    if (a->value_text != b->value_text && (!a->value_text || !b->value_text ||
        memcmp(a->value_text, b->value_text, a->value_text_len))) return false;
    return a->source_file == b->source_file || (a->source_file && b->source_file &&
        !strcmp(a->source_file, b->source_file));
}

static unsigned find_shared_pseudo_reset(DomDocument* owner, const CssDeclaration& reset) {
    if (!owner || !owner->document_pool) return 0;
    Pool* pool = owner->document_pool;
    DomSharedPseudoResets* cache = owner->services.shared_pseudo_resets;
    if (!cache) {
        cache = (DomSharedPseudoResets*)pool_calloc(pool, sizeof(DomSharedPseudoResets));
        if (!cache) return 0;
        owner->services.shared_pseudo_resets = lam::own(cache);
    }
    for (unsigned i = 0; i < cache->count; i++) {
        if (pseudo_reset_equal(&reset, style_tree_get_declaration(cache->styles[i], CSS_PROPERTY_BOX_SIZING)))
            return i + 1;
    }
    if (cache->count >= DomSharedPseudoResets::capacity) return 0;
    StyleTree* tree = style_tree_create(pool);
    if (!tree) return 0;
    CssDeclaration* declaration = css_declaration_clone_owned(&reset, reset.specificity, reset.origin, pool);
    if (!declaration || !style_tree_apply_declaration(tree, declaration)) {
        if (declaration) css_declaration_destroy_owned(declaration, pool);
        style_tree_destroy_owned(tree);
        return 0;
    }
    style_tree_init_declaration_cache(tree);
    cache->styles[cache->count++] = lam::own(tree);
    return cache->count;
}

static bool share_pseudo_reset(DomElement* element, CssRule* rule, CssSpecificity specificity,
                               PseudoStyleKind kind, CssCascadeScope scope, const CssSelector* selector) {
    if (!is_universal_pseudo_reset(selector, kind)) return false;
    PseudoStyle* group = element->pseudo_style_group();
    StyleTree* local = group ? group->styles[kind].get() : nullptr;
    if (local && local->declaration_count) return false;
    const CssDeclaration* declaration = pseudo_reset_declaration(rule);
    if (!declaration) return false;
    CssDeclaration reset = *declaration;
    reset.specificity = specificity;
    reset.specificity.important = declaration->important;
    reset.origin = rule->origin;
    reset.scope = scope;
    reset.source_order = 1; // compare the rank of a standalone declaration in the shared tree.
    unsigned previous = element->shared_pseudo_reset_slot(kind);
    if (previous) {
        // a second distinct rule requires a private cascade with the first rule seeded into it.
        return pseudo_reset_equal(&reset, style_tree_get_declaration(
            element->shared_pseudo_style(kind), CSS_PROPERTY_BOX_SIZING));
    }
    unsigned slot = find_shared_pseudo_reset(element->storage_owner(), reset);
    if (!slot) return false;
    if (local) {
        style_tree_retire_borrow_source(local);
        group->styles[kind] = nullptr;
        bool occupied = false;
        for (const auto& style : group->styles) occupied |= (bool)style;
        if (!occupied) {
            element->release_pseudo_style_group();
            if (element->ext->empty()) element->release_ext();
        }
    }
    element->set_shared_pseudo_reset_slot(kind, slot);
    return true;
}

int dom_element_apply_pseudo_element_rule(DomElement* element, CssRule* rule,
                                          CssSpecificity specificity, int pseudo_element,
                                          CssCascadeScope scope, const CssSelector* selector) {
    log_debug("[CSS-PSEUDO] Applying pseudo-element rule to <%s>, pseudo_type=%d",
              element ? element->tag_name() : "NULL", pseudo_element);

    if (!element || !rule || !element->doc) {
        log_debug("[CSS-PSEUDO] Early return due to null element/rule/doc");
        return 0;
    }
    if (pseudo_element == PSEUDO_ELEMENT_SELECTION) {
        return dom_element_apply_selection_rule(element, rule, specificity, scope);
    }

    // Get the appropriate style tree for the pseudo-element
    PseudoStyleKind kind;
    const char* pseudo_name = nullptr;
    if (!dom_pseudo_style_kind(pseudo_element, &kind, &pseudo_name)) {
        log_debug("[CSS] Unknown pseudo-element type: %d", pseudo_element);
        return 0;
    }
    if (share_pseudo_reset(element, rule, specificity, kind, scope, selector)) {
        element->advance_style_version();
        element->set_needs_style_recompute(true);
        return (int)rule->data.style_rule.declaration_count;
    }
    lam::Own<StyleTree>* target_style = element->pseudo_style_slot(kind);
    if (!target_style) return 0;

    // Create style tree if needed
    if (!*target_style) {
        *target_style = lam::own(style_tree_create(element->storage_pool()));
        if (!*target_style) {
            log_error("[CSS] Failed to create style tree for %s", pseudo_name);
            return 0;
        }
    }

    int applied_count = 0;

    // Apply each declaration from the rule
    if (rule->type == CSS_RULE_STYLE && rule->data.style_rule.declarations) {
        for (size_t i = 0; i < rule->data.style_rule.declaration_count; i++) {
            CssDeclaration* decl = rule->data.style_rule.declarations[i];
            if (decl) {
                CssDeclaration* element_decl = css_declaration_clone_for_cascade(
                    decl, specificity, rule->origin, element->storage_pool());
                if (!element_decl) continue;
                element_decl->scope = scope;

                // Apply to pseudo-element style tree
                if (style_tree_apply_declaration(*target_style, element_decl)) {
                    applied_count++;
                    log_debug("[CSS] Applied %s property %d to <%s>",
                              pseudo_name, element_decl->property_code, element->tag_name());
                }
            }
        }
    }

    if (applied_count > 0) {
        element->advance_style_version();
        element->set_needs_style_recompute(true);
    }

    return applied_count;
}

StyleTree* dom_element_get_pseudo_style(DomElement* element, int pseudo_element) {
    if (!element) return nullptr;
    PseudoStyleKind kind;
    return dom_pseudo_style_kind(pseudo_element, &kind, nullptr) ? element->pseudo_style(kind) : nullptr;
}

// the pseudo-elements whose `content` generates boxes: ::before, ::after, ::marker
// and the page flow's footnote call and marker (CSS GCPM 3 §2.3)
static StyleTree* dom_generated_content_style(DomElement* element, int pseudo_element) {
    bool generated = pseudo_element == PSEUDO_ELEMENT_BEFORE || pseudo_element == PSEUDO_ELEMENT_AFTER ||
        pseudo_element == PSEUDO_ELEMENT_MARKER || pseudo_element == PSEUDO_ELEMENT_FOOTNOTE_CALL ||
        pseudo_element == PSEUDO_ELEMENT_FOOTNOTE_MARKER;
    return generated ? dom_element_get_pseudo_style(element, pseudo_element) : nullptr;
}

CssDeclaration* dom_element_get_pseudo_element_value(DomElement* element,
                                                     CssPropertyCode property_code, int pseudo_element) {
    if (!element) {
        return NULL;
    }
    if (pseudo_element == PSEUDO_ELEMENT_SELECTION) {
        CssSelectionStyle* selection = style_epoch_selection_style(element, false);
        if (!selection) return nullptr;
        return property_code == CSS_PROPERTY_COLOR
            ? selection->color.source
            : property_code == CSS_PROPERTY_BACKGROUND_COLOR
                ? selection->background_color.source : nullptr;
    }

    StyleTree* style = dom_element_get_pseudo_style(element, pseudo_element);

    if (!style) {
        return NULL;
    }

    return style_tree_get_declaration(style, property_code);
}

bool dom_element_has_before_content(DomElement* element) {
    if (!element || !element->pseudo_style(PSEUDO_STYLE_BEFORE)) {
        return false;
    }

    CssDeclaration* content_decl = style_tree_get_declaration(
        element->pseudo_style(PSEUDO_STYLE_BEFORE), CSS_PROPERTY_CONTENT);

    if (!content_decl || !content_decl->value) {
        return false;
    }

    // Check if content value is not 'none' or 'normal'
    CssValue* value = content_decl->value;
    if (value->type == CSS_VALUE_TYPE_KEYWORD) {
        if (value->data.keyword == CSS_VALUE_NONE ||
            value->data.keyword == CSS_VALUE_NORMAL) {
            return false;
        }
    }

    return true;
}

bool dom_element_has_after_content(DomElement* element) {
    if (!element || !element->pseudo_style(PSEUDO_STYLE_AFTER)) {
        return false;
    }

    CssDeclaration* content_decl = style_tree_get_declaration(
        element->pseudo_style(PSEUDO_STYLE_AFTER), CSS_PROPERTY_CONTENT);

    if (!content_decl || !content_decl->value) {
        return false;
    }

    // Check if content value is not 'none' or 'normal'
    CssValue* value = content_decl->value;
    if (value->type == CSS_VALUE_TYPE_KEYWORD) {
        if (value->data.keyword == CSS_VALUE_NONE ||
            value->data.keyword == CSS_VALUE_NORMAL) {
            return false;
        }
    }

    return true;
}

/**
 * Resolve a CSS quote character (open-quote or close-quote) for an element.
 * Walks up the DOM tree to find the 'quotes' property, parses quote pairs,
 * and returns the appropriate character at the given depth.
 * CSS 2.1 §12.3.2: Quotes are nested; depth determines which pair to use.
 *
 * @param element The element with the ::before/::after pseudo-element
 * @param is_open_quote true for open-quote, false for close-quote
 * @param depth Quote nesting depth (0 = outermost)
 * @return The quote character string, or default quotes if none specified
 */
static const char* resolve_quote_char(DomElement* element, bool is_open_quote, int depth) {
    // Walk up DOM tree to find the 'quotes' property (it's inherited)
    DomElement* cur = element;
    CssDeclaration* quotes_decl = NULL;
    while (cur) {
        quotes_decl = dom_element_get_specified_value(cur, CSS_PROPERTY_QUOTES);
        if (quotes_decl && quotes_decl->value) break;
        cur = cur->parent_element();
    }

    return css_content_quote_char(quotes_decl ? quotes_decl->value : nullptr, is_open_quote, depth);
}

/**
 * Check if a CssValue represents an open-quote or close-quote content value.
 * Returns 1 for open-quote, 2 for close-quote, 0 for neither.
 */
StrView dom_element_get_pseudo_element_content(DomElement* element, int pseudo_element) {
    if (!element) return {};
    StyleTree* style = dom_generated_content_style(element, pseudo_element);
    CssDeclaration* declaration = style ? style_tree_get_declaration(style, CSS_PROPERTY_CONTENT) : nullptr;
    const CssValue* value = declaration ? declaration->value : nullptr;
    if (!value) return {};

    if (const char* attr_name = css_content_attribute_name(value)) {
        StrView attribute = element->get_attribute_view(attr_name);
        return attribute.str ? attribute : StrView{"", 0};
    }
    int quote_type = css_content_quote_type(value);
    if (quote_type == 1 || quote_type == 2) {
        const char* quote = resolve_quote_char(element, quote_type == 1, 0);
        return quote ? strview_from_cstr(quote) : StrView{};
    }
    if (quote_type == 3 || quote_type == 4) return {"", 0};

    // this lightweight query exposes just the first string in a content list.
    if (value->type == CSS_VALUE_TYPE_LIST && value->data.list.count > 0) value = value->data.list.values[0];
    return value && value->type == CSS_VALUE_TYPE_STRING && value->data.string
        ? strview_from_cstr(value->data.string) : StrView{};
}

/**
 * Get pseudo-element content with counter resolution
 * This version handles counter() and counters() functions
 */
struct DomContentBindings { DomElement* element; void* counters; DomContentFunctionHook hook; void* hook_context; };

static StrView dom_content_attribute(void* context, const char* name) {
    return ((DomContentBindings*)context)->element->get_attribute_view(name);
}
static const char* dom_content_quote(void* context, bool open, int depth) {
    return resolve_quote_char(((DomContentBindings*)context)->element, open, depth);
}
static bool dom_content_function(void* context, const CssFunction* function, StrBuf* text) {
    DomContentBindings* bindings = (DomContentBindings*)context;
    if (bindings->hook) {
        bool handled = false;
        bool ok = bindings->hook(bindings->hook_context, bindings->element, function, text, &handled);
        if (handled) return ok;
    }
    bool multiple = css_function_name_is(function, "counters");
    if (!multiple && !css_function_name_is(function, "counter")) return true;
    if (!bindings->counters || function->arg_count < (multiple ? 2 : 1)) return true;
    const char* name = css_value_identifier_name(function->args[0]);
    if (!name) return false;
    const char* separator = multiple ? css_value_identifier_name(function->args[1]) : nullptr;
    int style_index = multiple ? 2 : 1;
    uint32_t style = function->arg_count > style_index && function->args[style_index]->type == CSS_VALUE_TYPE_KEYWORD
        ? function->args[style_index]->data.keyword : CSS_VALUE_DECIMAL;
    char buffer[256] = {};
    int length = multiple ? css_counters_format(bindings->counters, name, separator ? separator : ".", style, buffer, sizeof(buffer))
        : css_counter_format(bindings->counters, name, style, buffer, sizeof(buffer));
    if (length < 0 || (size_t)length >= sizeof(buffer)) return false;
    strbuf_append_str_n(text, buffer, (size_t)length);
    return true;
}

bool dom_element_append_content(DomElement* element, const CssValue* value,
        void* counters, int* quote_depth, StrBuf* text, DomContentFunctionHook hook, void* hook_context) {
    if (!element) return false;
    DomContentBindings data = {element, counters, hook, hook_context};
    CssContentBindings bindings = {&data, dom_content_attribute, dom_content_quote, dom_content_function};
    return css_content_append(value, &bindings, quote_depth, text);
}

StrView dom_element_get_pseudo_element_content_with_counters(
        DomElement* element, int pseudo_element, void* counter_context, Arena* arena,
        int* quote_depth, DomContentFunctionHook hook, void* hook_context) {
    if (!element || !arena) return {};
    StyleTree* style = dom_generated_content_style(element, pseudo_element);
    const CssDeclaration* declaration = style ? style_tree_get_declaration(style, CSS_PROPERTY_CONTENT) : nullptr;
    if (!declaration || !declaration->value) return {};
    StrBuf* text = strbuf_new();
    if (!text) return {};
    int local_quote_depth = 0;
    bool ok = dom_element_append_content(element, declaration->value, counter_context,
        quote_depth ? quote_depth : &local_quote_depth, text, hook, hook_context);
    const char* result = ok ? arena_dup_n(arena, text->str ? text->str : "", text->length) : nullptr;
    StrView content = result ? StrView{result, text->length} : StrView{};
    strbuf_free(text);
    return content;
}

// ============================================================================
// DOM Tree Navigation
// ============================================================================

DomElement* DomElement::parent_element() const {
    return parent && parent->is_element() ? parent->as_element() : nullptr;
}

static DomElement* dom_element_in_sibling_direction(DomNode* node, bool forward) {
    // text and comment nodes share these chains; never reinterpret them as elements.
    while (node && !node->is_element()) node = forward ? node->next_sibling.get() : node->prev_sibling.get();
    return node ? node->as_element() : nullptr;
}

DomElement* DomElement::first_child_element() const {
    return dom_element_in_sibling_direction(first_child, true);
}

DomElement* DomElement::last_child_element() const {
    return dom_element_in_sibling_direction(last_child, false);
}

DomElement* DomElement::next_sibling_element() const {
    return dom_element_in_sibling_direction(next_sibling, true);
}

DomElement* DomElement::prev_sibling_element() const {
    return dom_element_in_sibling_direction(prev_sibling, false);
}

/**
 * Link child element to parent in DOM sibling chain only.
 * Use this when the child is ALREADY in the parent's Lambda tree.
 * Does NOT modify the Lambda tree - only updates DOM navigation pointers.
 *
 * @param parent Parent element
 * @param child Child element to link (must already exist in parent's Lambda tree)
 * @return true on success, false on error
 */
bool DomElement::link_child(DomElement* child) {
    DomElement* parent = this;
    if (!child) {
        log_error("dom_element_link_child: invalid arguments");
        return false;
    }

    return dom_append_to_sibling_chain(parent, child);
}

/**
 * Append child element to parent, updating BOTH Lambda tree AND DOM sibling chain.
 * Use this when adding a NEW child that is NOT yet in the parent's Lambda tree.
 *
 * For children already in the Lambda tree (e.g., when building DOM wrappers from
 * existing Lambda structures), use link_child() instead.
 *
 * @param parent Parent element (must have Lambda backing)
 * @param child Child element (must have Lambda backing)
 * @return true on success, false on error
 */
bool DomElement::append_child(DomElement* child) {
    DomElement* parent = this;
    if (!child) {
        log_error("dom_element_append_child: invalid arguments");
        return false;
    }

    if (parent->is_synthetic() || child->is_synthetic()) {
        // Generated boxes have no Lambda tree to edit; method overload resolution
        // still selects this DomElement overload, so preserve the DomNode chain path.
        return DomNode::append_child(static_cast<DomNode*>(child));
    }
    if (!parent->doc || !parent->doc->input) {
        log_error("dom_element_append_child: backed parent requires an input context");
        return false;
    }

    Element* parent_backing = dom_element_to_element(parent);
    Element* child_backing = dom_element_to_element(child);
    log_debug("dom_element_append_child: appending to Lambda tree (length before=%lld)", parent_backing->length);

    // Preserve this live wrapper even when its detached document is non-UI.
    MarkEditor editor(parent->doc, EDIT_MODE_INLINE);
    Item result = editor.dom_append_child(
        {.element = parent_backing},
        {.element = child_backing}
    );

    if (!result.element) {
        log_error("dom_element_append_child: failed to append to Lambda tree");
        return false;
    }

    if (result.element != parent_backing) {
        log_error("dom_element_append_child: inline editor changed backing identity");
        return false;
    }
    log_debug("dom_element_append_child: Lambda tree updated (length after=%lld)", parent_backing->length);

    // Update DOM sibling chain (skip in ui_mode: MarkEditor's dom_relink_children already linked)
    bool is_shadow_root = parent->tag_name() &&
        strcmp(parent->tag_name(), "#document-fragment") == 0 &&
        parent->shadow_host_element() != nullptr;
    bool child_is_linked = false;
    for (DomNode* current = parent->first_child; current; current = current->next_sibling) {
        if (current == (DomNode*)child) {
            child_is_linked = true;
            break;
        }
    }
    if (!parent->doc->input->ui_mode || (is_shadow_root && !child_is_linked)) {
        // ShadowRoot's backing relinker omits detached fragment children in UI mode;
        // preserve the DOM chain so flattened-tree layout can discover the template.
        dom_append_to_sibling_chain(parent, child);
    }
    dom_move_generated_after_to_end(parent);
    dom_document_process_metadata_insertion(parent->doc, child);
    log_debug("dom_element_append_child: appended element to parent (both Lambda tree and DOM chain updated)");

    return true;
}

bool DomElement::remove_child(DomElement* child) {
    return child && DomNode::remove_child(static_cast<DomNode*>(child));
}

bool DomElement::insert_before(DomElement* new_child, DomElement* reference_child) {
    return reference_child ? DomNode::insert_before(new_child, reference_child) : append_child(new_child);
}

bool dom_node_replace_in_parent(DomElement* parent, DomNode* old_child, DomNode* new_child) {
    if (!parent || !old_child || !new_child) return false;
    if (old_child->parent != parent) return false;
    if (old_child == new_child) return true;
    for (DomNode* ancestor = parent; ancestor; ancestor = ancestor->parent)
        if (ancestor == new_child) return false;
    dom_unlink_from_sibling_chain(new_child);

    // the documentElement omits its reverse doctype link; retain that forward sibling.
    DomNode* previous = dom_previous_linked_sibling(parent, old_child);
    if (!previous && parent->first_child != old_child) {
        for (DomNode* sibling = parent->first_child; sibling; sibling = sibling->next_sibling) {
            if (sibling->next_sibling == old_child) {
                previous = sibling;
                break;
            }
        }
    }

    // Reinsertion before the retirement checkpoint cancels deferred recycling.
    dom_node_cancel_detached(parent->doc, new_child);

    // splice new_child into old_child's position in the linked list
    new_child->parent = lam::up(parent);
    new_child->prev_sibling = old_child->prev_sibling;
    new_child->next_sibling = old_child->next_sibling;

    if (previous) {
        previous->next_sibling = lam::own(new_child);
    } else {
        parent->first_child = lam::own(new_child);
    }

    if (old_child->next_sibling) {
        old_child->next_sibling->prev_sibling = lam::up(new_child);
    } else {
        parent->last_child = lam::up(new_child);
    }

    old_child->parent = nullptr;
    old_child->prev_sibling = nullptr;
    old_child->next_sibling = nullptr;
    dom_node_schedule_detached(parent->doc, old_child);
    dom_document_process_metadata_insertion(parent->doc, new_child);
    return true;
}

// ============================================================================
// Structural Queries
// ============================================================================

bool DomElement::is_first_child() {
    DomElement* element = this;
    if (!element->parent) {
        return false;
    }

    // CSS 2.1 §5.11.1: :first-child matches an element that is the first
    // child ELEMENT of its parent. Text nodes are not counted.
    DomElement* parent = static_cast<DomElement*>(dom_source_parent(element));
    DomNode* child = dom_source_child(parent, true);
    while (child) {
        if (dom_is_css_element_child(child)) {
            return child == (DomNode*)element;
        }
        child = dom_source_sibling(child, true);
    }
    return false;
}

bool DomElement::is_last_child() {
    DomElement* element = this;
    if (!element->parent) {
        return false;
    }

    // CSS 2.1 §5.11.1: :last-child matches an element that is the last
    // child ELEMENT of its parent. Text nodes after it are not counted.
    DomNode* sibling = dom_source_sibling(element, true);
    while (sibling) {
        if (dom_is_css_element_child(sibling)) {
            return false;
        }
        sibling = dom_source_sibling(sibling, true);
    }
    return true;
}

bool DomElement::is_only_child() {
    DomElement* element = this;
    if (!element->parent) {
        return false;
    }

    // CSS Selectors §6.6.1.6: :only-child matches when the element is the
    // only child ELEMENT of its parent. Equivalent to :first-child:last-child.
    return is_first_child() && is_last_child();
}

int DomElement::child_index() {
    DomElement* element = this;
    if (!element->parent) {
        return -1;
    }

    // Count only element children (not text nodes or comments)
    // According to CSS spec, :nth-child() counts only element nodes
    int index = 0;
    DomElement* parent = static_cast<DomElement*>(dom_source_parent(element));
    DomNode* sibling = dom_source_child(parent, true);

    while (sibling && sibling != element) {
        // Only count element nodes for nth-child
        if (dom_is_css_element_child(sibling)) {
            index++;
        }
        sibling = dom_source_sibling(sibling, true);
    }

    return (sibling == element) ? index : -1;
}

int DomElement::child_count() {
    DomElement* element = this;

    int count = 0;
    DomNode* child = element->first_child;

    while (child) {
        count++;
        child = child->next_sibling;
    }

    return count;
}

int DomElement::count_child_elements() {
    DomElement* element = this;

    int count = 0;
    DomNode* child = dom_source_child(element, true);

    while (child) {
        // Count source element children; generated layout nodes are not DOM children.
        if (dom_is_css_element_child(child)) {
            count++;
        }
        child = dom_source_sibling(child, true);
    }

    return count;
}

bool DomElement::matches_nth_child(int a, int b) {
    int index = child_index();
    if (index < 0) {
        return false;
    }

    // nth-child is 1-based
    int n = index + 1;

    // Check if n matches an+b for some non-negative integer
    if (a == 0) {
        return n == b;
    }

    int diff = n - b;
    if (diff < 0) {
        return false;
    }

    return (diff % a) == 0;
}

// ============================================================================
// Utility Functions
// ============================================================================

void dom_element_get_style_stats(DomElement* element,
                                 int* specified_count,
                                 int* computed_count,
                                 int* total_declarations) {
    if (!element) {
        if (specified_count) *specified_count = 0;
        if (computed_count) *computed_count = 0;
        if (total_declarations) *total_declarations = 0;
        return;
    }

    int total_nodes = 0;
    int total_decls = 0;
    double avg_weak = 0.0;

    if (element->specified_style) {
        style_tree_get_statistics(element->specified_style, &total_nodes, &total_decls, &avg_weak);
        if (specified_count) *specified_count = total_nodes;
        if (total_declarations) *total_declarations = total_decls;
    }
}

DomElement* dom_element_clone(DomElement* source, Pool* pool) {
    if (!source || !pool) {
        return NULL;
    }

    // All DomElements must have backing Lambda element
    if (source->is_synthetic() || !source->doc) {
        log_error("dom_element_clone: source element must have Lambda backing and doc");
        return NULL;
    }

    // Use MarkBuilder to deep copy the backing Lambda element
    MarkBuilder builder(source->doc->input);
    Item cloned_elem = builder.deep_copy({.element = dom_element_to_element(source)});

    if (!cloned_elem.element) {
        log_error("dom_element_clone: MarkBuilder deep_copy failed");
        return NULL;
    }

    // Create a new document for the clone (using the same input)
    DomDocument* clone_doc = dom_document_create(source->doc->input);
    if (!clone_doc) {
        log_error("dom_element_clone: failed to create document for clone");
        return NULL;
    }
    // The clone's backing tree remains allocated in the source Input.
    dom_document_borrow_input_resources(clone_doc);

    // Build DomElement wrapper from the cloned Lambda element
    DomElement* clone = build_dom_tree_from_element(cloned_elem.element, clone_doc, nullptr);
    if (!clone) {
        log_error("dom_element_clone: build_dom_tree_from_element failed");
        dom_document_destroy(clone_doc);
        return NULL;
    }

    // Copy classes (if not already copied by build_dom_tree_from_element)
    for (int i = 0; i < source->class_count(); i++) {
        if (!clone->has_class(source->class_names()[i])) {
            clone->add_class(source->class_names()[i]);
        }
    }

    // Copy style trees. NOTE: style_tree_clone is a SHALLOW clone — the cloned
    // tree shares (refcounts) the source's CssDeclaration/CssValue objects, which
    // remain owned by the SOURCE document's pool (see style_tree_clone contract).
    // The source document must outlive this clone. A true deep copy independent of
    // the source pool is not yet available.
    if (source->specified_style) {
        clone->specified_style = lam::shared(style_tree_clone(source->specified_style, pool));
    }

    // Note: Children are not cloned - caller should handle that if needed

    return clone;
}// ============================================================================
// DOM Text Node Implementation
// ============================================================================

DomText* DomText::create_in(Arena* arena) {
    if (!arena) return nullptr;
    // Arena zeroing is the construction contract; only the discriminator is non-zero.
    DomText* text_node = (DomText*)arena_calloc(arena, sizeof(DomText));
    if (text_node) text_node->node_type = DOM_NODE_TEXT;
    return text_node;
}

DomText* DomText::create_in(Pool* pool) {
    if (!pool) return nullptr;
    DomText* text_node = (DomText*)pool_calloc(pool, sizeof(DomText));
    if (text_node) text_node->node_type = DOM_NODE_TEXT;
    return text_node;
}

DomText* DomText::create(String* native_string, DomElement* parent_element) {
    if (!native_string || !parent_element) {
        log_error("DomText::create: native_string and parent_element required");
        return nullptr;
    }

    if (!parent_element->doc) {
        log_error("DomText::create: parent_element has no document");
        return nullptr;
    }

    DomText* text_node = create_detached(native_string, parent_element->doc);
    if (!text_node) return nullptr;
    text_node->parent = lam::up(parent_element);

    log_debug("DomText::create: created backed text node, text='%s'", native_string->chars);
    return text_node;
}

DomText* DomText::create_copy(const char* text, size_t len,
                              DomElement* parent_element) {
    if (!parent_element || !parent_element->doc || (!text && len)) return nullptr;
    DomText* text_node = create_detached_copy(parent_element->doc, text, len);
    if (text_node) text_node->parent = lam::up(parent_element);
    return text_node;
}

DomText* DomText::create_detached(String* native_string, DomDocument* doc) {
    if (!native_string) {
        log_error("DomText::create_detached: native_string required");
        return nullptr;
    }
    if (!doc || !doc->node_arena) {
        log_error("DomText::create_detached: doc with arena required");
        return nullptr;
    }

    // Arena zeroing supplies every null/zero default omitted below.
    DomText* text_node = create_in(doc->node_arena);
    if (!text_node) {
        log_error("DomText::create_detached: arena_calloc failed");
        return nullptr;
    }

    text_node->id = dom_document_alloc_node_id(doc);
    text_node->native_string = lam::up(native_string);
    text_node->text = lam::up(native_string->chars);
    text_node->length = native_string->len;

    if (!dom_node_registry_register(doc, text_node, sizeof(DomText), true)) {
        return nullptr;
    }
    dom_node_set_backing_value(doc, text_node, Item{.item = s2it(native_string)});

    return text_node;
}

// the String remains the start of its pool allocation; the unaligned trailer follows its capacity.
static void* dom_owned_string_alloc(void* owner, size_t size) {
    if (size > SIZE_MAX - sizeof(Pool*)) return nullptr;
    Pool* pool = (Pool*)owner;
    auto* bytes = (uint8_t*)pool_alloc(pool, size + sizeof(pool));
    if (bytes) memcpy(bytes + size, &pool, sizeof(pool));
    return bytes;
}

Pool* dom_text_owned_string_pool(const DomText* text) {
    if (!text || !text->owns_native_string()) return nullptr;
    const String* string = text->native_string;
    Pool* pool;
    memcpy(&pool, (const uint8_t*)string + sizeof(String) + string->len + 1, sizeof(pool));
    return pool;
}

String* dom_document_create_string(DomDocument* doc, const char* text, size_t len) {
    if (!doc || !doc->document_pool || (!text && len > 0)) return nullptr;
    return string_from_strview_alloc(strview_init(text ? text : "", len), doc->document_pool, dom_owned_string_alloc);
}

bool dom_text_adopt_document_string(DomText* text_node, DomDocument* doc,
                                    String* string) {
    if (!text_node || !doc || !doc->document_pool || !string) return false;
    if (text_node->owns_native_string() && text_node->native_string != string) {
        // Generated and mutation strings have single-node ownership; replacing
        // one must reclaim it immediately instead of waiting for document exit.
        pool_free(dom_text_owned_string_pool(text_node), text_node->native_string);
    }
    text_node->native_string = lam::up(string);
    text_node->text = lam::up(string->chars);
    text_node->length = string->len;
    text_node->set_owns_native_string(true);
    dom_node_set_backing_value(doc, text_node, Item{.item = s2it(string)});
    return true;
}

void dom_text_release_retired_storage(DomDocument* doc, DomText* text_node) {
    if (!doc || !doc->document_pool || !text_node ||
        !text_node->owns_native_string()) return;
    pool_free(dom_text_owned_string_pool(text_node), text_node->native_string);
    text_node->native_string = nullptr;
    text_node->text = nullptr;
    text_node->length = 0;
    text_node->set_owns_native_string(false);
}

DomText* DomText::create_detached_copy(DomDocument* doc,
                                       const char* text, size_t len) {
    if (!doc || !doc->node_arena || (!text && len)) return nullptr;
    DomText* text_node = create_in(doc->node_arena, len);
    if (!text_node) return nullptr;
    String* string = dom_text_to_string(text_node);
    text_node->node_flags |= DOM_NODE_FLAG_TEXT_REINSERTABLE;
    string->flags = 0;
    string->is_ascii = str_is_ascii(text ? text : "", len) ? 1 : 0;
    str_copy(string->chars, len + 1, text, len);
    text_node->id = dom_document_alloc_node_id(doc);
    size_t primary_size = sizeof(DomText) + sizeof(String) + len + 1;
    if (!dom_node_registry_register(doc, text_node, primary_size, true)) return nullptr;
    return text_node;
}

DomText* DomText::create_symbol(const char* name, size_t len,
                                DomElement* parent_element) {
    if (!name || len == 0 || !parent_element) {
        log_error("DomText::create_symbol: name and parent_element required");
        return nullptr;
    }

    if (!parent_element->doc) {
        log_error("DomText::create_symbol: parent_element has no document");
        return nullptr;
    }

    // Arena zeroing supplies every null/zero default omitted below.
    DomText* text_node = create_in(parent_element->doc->node_arena);
    if (!text_node) {
        log_error("DomText::create_symbol: arena_calloc failed");
        return nullptr;
    }

    text_node->id = dom_document_alloc_node_id(parent_element->doc);
    text_node->parent = lam::up(parent_element);
    text_node->text = lam::up(name);
    text_node->length = len;
    text_node->set_symbol(true);

    if (!dom_node_registry_register(parent_element->doc, text_node,
                                    sizeof(DomText), true)) {
        return nullptr;
    }

    log_debug("DomText::create_symbol: created symbol node, name='%.*s'", (int)len, name);
    return text_node;
}

DomText* DomText::create_in(Arena* arena, size_t inline_string_length) {
    if (!arena || inline_string_length > UINT32_MAX ||
        inline_string_length > SIZE_MAX - sizeof(DomText) - sizeof(String) - 1) return nullptr;
    size_t total = sizeof(DomText) + sizeof(String) + inline_string_length + 1;
    // The inline Lambda String shares the same zeroed arena allocation as its node.
    DomText* text_node = (DomText*)arena_calloc(arena, total);
    if (!text_node) return nullptr;
    text_node->node_type = DOM_NODE_TEXT;
    text_node->node_flags |= DOM_NODE_FLAG_INLINE_STRING;
    String* string = dom_text_to_string(text_node);
    string->len = (uint32_t)inline_string_length;
    text_node->native_string = lam::up(string);
    text_node->text = lam::up(string->chars);
    text_node->length = inline_string_length;
    return text_node;
}

DomText* dom_text_create(String* native_string, DomElement* parent_element) {
    return DomText::create(native_string, parent_element);
}

DomText* dom_text_create_detached(String* native_string, DomDocument* doc) {
    return DomText::create_detached(native_string, doc);
}

void dom_text_destroy(DomText* text_node) {
    if (!text_node) {
        return;
    }
    // Note: Memory is pool-allocated, so it will be freed when pool is destroyed
}

const char* dom_text_get_content(DomText* text_node) {
    return text_node ? text_node->text : NULL;
}

bool dom_text_set_content(DomText* text_node, const char* new_content) {
    if (!text_node || !new_content) {
        log_error("dom_text_set_content: invalid parameters");
        return false;
    }

    if (!text_node->native_string || !text_node->parent) {
        log_error("dom_text_set_content: text node not backed by Lambda");
        return false;
    }

    DomElement* parent = (DomElement*)text_node->parent;
    if (!parent->doc) {
        log_error("dom_text_set_content: parent element has no document");
        return false;
    }

    String* replacement = dom_document_create_string(parent->doc, new_content, strlen(new_content));
    if (!replacement) return false;
    // replacing a character payload must not relink children: Mark relinking can
    // preserve the old wrapper beside its replacement, making identity repair self-link.
    if (!dom_text_replace_backed_string(text_node, replacement)) {
        pool_free(parent->doc->document_pool, replacement);
        return false;
    }
    parent->invalidate_intrinsic_inputs();
    for (DomNode* node = text_node; node; node = node->parent) node->layout_dirty = true;
    log_debug("dom_text_set_content: replaced character payload without changing sibling links");
    return true;
}

bool dom_text_is_backed(DomText* text_node) {
    return text_node && text_node->native_string && text_node->parent;
}

static int64_t dom_text_find_backed_child_index(DomText* text_node) {
    if (!text_node || !text_node->parent || !text_node->native_string) return -1;
    DomElement* parent = (DomElement*)text_node->parent;
    return dom_element_backing(parent) ? dom_backed_node_index(parent, text_node) : -1;
}

int64_t dom_text_get_child_index(DomText* text_node) {
    if (!text_node || !text_node->parent || !text_node->native_string) {
        log_error("dom_text_get_child_index: text node not backed");
        return -1;
    }

    if (!dom_element_backing((DomElement*)text_node->parent)) {
        log_error("dom_text_get_child_index: parent has no native_element");
        return -1;
    }

    int64_t child_idx = dom_text_find_backed_child_index(text_node);
    if (child_idx >= 0) {
        log_debug("dom_text_get_child_index: found at index %lld", child_idx);
        return child_idx;
    }

    log_error("dom_text_get_child_index: native_string not found in parent (may have been removed)");
    return -1;
}

bool dom_text_replace_backed_string(DomText* text_node, String* replacement) {
    if (!text_node || !replacement || !dom_text_is_backed(text_node)) return false;
    DomElement* parent = (DomElement*)text_node->parent;
    if (!parent || !parent->doc || !parent->doc->document_pool) return false;

    int64_t child_idx = dom_text_find_backed_child_index(text_node);
    Element* parent_elem = dom_element_to_element(parent);
    if (child_idx < 0 || !parent_elem) return false;

    // retain the live wrapper while replacing its Mark item; rebuilding the
    // sibling chain here invalidates ranges and editor selections mid-edit.
    parent_elem->items[child_idx] = (Item){.item = s2it(replacement)};
    return dom_text_adopt_document_string(text_node, parent->doc, replacement);
}

bool dom_text_remove(DomText* text_node) {
    if (!text_node) {
        log_error("dom_text_remove: null text node");
        return false;
    }

    if (!dom_text_is_backed(text_node)) {
        log_error("dom_text_remove: text node not backed");
        return false;
    }

    DomElement* parent = (DomElement*)text_node->parent;
    if (!parent->doc) {
        log_error("dom_text_remove: parent element has no document");
        return false;
    }

    // Get current child index
    int64_t child_idx = dom_text_find_backed_child_index(text_node);
    if (child_idx < 0) {
        int nested = dom_remove_nested_backed_child(parent, text_node);
        if (nested) return nested > 0;
        log_error("dom_text_remove: failed to get child index");
        return false;
    }

    // Remove from Lambda parent Element's children array
    MarkEditor editor(parent->doc, EDIT_MODE_INLINE);
    Item result = editor.dom_delete_child(
        {.element = dom_element_to_element(parent)},
        child_idx
    );

    if (!result.element) {
        log_error("dom_text_remove: failed to delete child");
        return false;
    }

    if (result.element != dom_element_to_element(parent)) {
        log_error("dom_text_remove: inline editor changed backing identity");
        return false;
    }

    // DomNode::remove_child handles both the current chain and wrappers whose
    // links were superseded by MarkEditor relinking.
    if (!((DomNode*)parent)->remove_child(text_node)) {
        log_error("dom_text_remove: failed to unlink DOM text node");
        return false;
    }

    dom_text_forget_removed_source(text_node);
    log_debug("dom_text_remove: removed text node at index %lld", child_idx);
    return true;
}

DomText* DomElement::append_text(const char* text_content) {
    DomElement* parent = this;
    if (!text_content) {
        log_error("dom_element_append_text: invalid parameters");
        return nullptr;
    }

    if (parent->is_synthetic() || !parent->doc) {
        log_error("dom_element_append_text: parent element must be backed");
        return nullptr;
    }

    // Create String item via MarkBuilder
    MarkEditor editor(parent->doc, EDIT_MODE_INLINE);
    String* s = dom_create_mutation_string(
        editor.builder(), strview_from_cstr(text_content), parent->doc->input->ui_mode);
    if (!s) {
        log_error("dom_element_append_text: failed to create string");
        return nullptr;
    }
    Item string_item = (Item){.item = s2it(s)};

    // Append to parent Element's children via MarkEditor
    Item result = editor.dom_append_child(
        {.element = dom_element_to_element(parent)},
        string_item
    );

    if (!result.element) {
        log_error("dom_element_append_text: failed to append child");
        return nullptr;
    }

    DomText* text_node;
    String* string_value = string_item.get_string();
    if (!string_value) {
        log_error("dom_element_append_text: failed to read string item");
        return nullptr;
    }
    if (parent->doc->input->ui_mode) {
        // Check if DomText is embedded before the String (arena-allocated)
        DomText* candidate = dom_text_from_fat_string(parent->doc, string_value);
        if (candidate) {
            text_node = candidate;
        } else {
            text_node = nullptr;
            DomNode* relinked = parent->last_child;
            if (relinked && relinked->is_text()) {
                DomText* relinked_text = relinked->as_text();
                if (relinked_text && relinked_text->native_string == string_value) {
                    text_node = relinked_text;
                }
            }
            if (!text_node) {
                text_node = DomText::create(string_value, parent);
                if (text_node) dom_append_to_sibling_chain(parent, text_node);
            }
        }
    } else {
        // Create separate DomText wrapper with Lambda backing
        text_node = DomText::create(string_value, parent);
        if (!text_node) {
            log_error("dom_element_append_text: failed to create DomText");
            return nullptr;
        }
        dom_append_to_sibling_chain(parent, text_node);
    }

    if (result.element != dom_element_to_element(parent)) {
        log_error("dom_element_append_text: inline editor changed backing identity");
        return nullptr;
    }

    if (text_node) text_node->node_flags |= DOM_NODE_FLAG_TEXT_REINSERTABLE;
    log_debug("dom_element_append_text: appended text '%s'", text_content);

    return text_node;
}

// ============================================================================
// DOM Comment/DOCTYPE Node Implementation
// ============================================================================

bool dom_is_comment_tag(const char* tag_name) {
    return tag_name && (strcmp(tag_name, "!--") == 0 ||
        strcmp(tag_name, "#comment") == 0 || str_ieq_cstr(tag_name, "!DOCTYPE"));
}

DomComment* DomComment::create(Element* native_element, DomElement* parent_element) {
    if (!native_element || !parent_element) {
        log_error("DomComment::create: native_element and parent_element required");
        return nullptr;
    }

    if (!parent_element->doc) {
        log_error("DomComment::create: parent_element has no document");
        return nullptr;
    }

    DomComment* comment_node = create_detached(native_element, parent_element->doc);
    if (!comment_node) return nullptr;
    comment_node->parent = lam::up(parent_element);
    log_debug("DomComment::create: attached comment (tag=%s, content='%s')",
              comment_node->tag_name, comment_node->content);
    return comment_node;
}

DomComment* DomComment::create_detached(Element* native_element, DomDocument* doc) {
    if (!native_element) {
        log_error("DomComment::create_detached: native_element required");
        return nullptr;
    }
    if (!doc || !doc->node_arena) {
        log_error("DomComment::create_detached: doc with arena required");
        return nullptr;
    }

    TypeElmt* type = (TypeElmt*)native_element->type;
    const char* tag_name = type ? type->name.str : nullptr;
    if (!tag_name) {
        log_error("DomComment::create_detached: no tag name");
        return nullptr;
    }

    DomNodeType node_type;
    if (str_ieq_cstr(tag_name, "!DOCTYPE")) {
        node_type = DOM_NODE_DOCTYPE;
    } else if (dom_is_comment_tag(tag_name)) {
        node_type = DOM_NODE_COMMENT;
    } else {
        log_error("DomComment::create_detached: not a comment or DOCTYPE: %s", tag_name);
        return nullptr;
    }

    // Arena zeroing supplies every null/zero default omitted below.
    DomComment* comment_node = (DomComment*)arena_calloc(doc->node_arena, sizeof(DomComment));
    if (!comment_node) {
        log_error("DomComment::create_detached: arena_calloc failed");
        return nullptr;
    }

    comment_node->id = dom_document_alloc_node_id(doc);
    comment_node->node_type = node_type;
    comment_node->native_element = lam::up(native_element);
    comment_node->tag_name = lam::up(tag_name);  // RETAINED_FIELD_OK: interned reference type name, no allocation retained

    if (native_element->length > 0) {
        Item first_item = native_element->items[0];
        if (get_type_id(first_item) == LMD_TYPE_STRING) {
            String* content_str = first_item.get_string();
            if (content_str) {
                comment_node->content = lam::up(content_str->chars);
                comment_node->length = content_str->len;
            }
        }
    }
    if (!comment_node->content) {
        ElementReader reader(native_element);
        String* data_attr = reader.get_attr("data").asString();
        if (!data_attr) {
            ConstItem attr_value = native_element->get_attr("data");
            data_attr = attr_value.string();
        }
        if (data_attr) {
            comment_node->content = lam::up(data_attr->chars);
            comment_node->length = data_attr->len;
        }
    }

    if (!comment_node->content) {
        comment_node->content = lam::up("");
    }

    if (!dom_node_registry_register(doc, comment_node, sizeof(DomComment), true)) {
        return nullptr;
    }
    dom_node_set_backing_source(doc, comment_node, native_element);

    return comment_node;
}

DomComment* dom_comment_create_detached(Element* native_element, DomDocument* doc) {
    return DomComment::create_detached(native_element, doc);
}

void dom_comment_destroy(DomComment* comment_node) {
    if (!comment_node) {
        return;
    }
    // Note: Memory is pool-allocated, so it will be freed when pool is destroyed
}

// ============================================================================
// Backed DomComment Operations (Lambda Integration)
// ============================================================================

bool dom_comment_is_backed(DomComment* comment_node) {
    return comment_node && comment_node->native_element && comment_node->parent;
}

int64_t dom_comment_get_child_index(DomComment* comment_node) {
    if (!comment_node || !comment_node->parent || !comment_node->native_element) {
        log_error("dom_comment_get_child_index: comment node not backed");
        return -1;
    }

    Element* parent_elem = dom_element_backing((DomElement*)comment_node->parent);
    if (!parent_elem) {
        log_error("dom_comment_get_child_index: parent has no native_element");
        return -1;
    }

    int64_t child_idx = dom_backed_node_index((DomElement*)comment_node->parent, comment_node);
    if (child_idx >= 0) {
        log_debug("dom_comment_get_child_index: found at index %lld", child_idx);
        return child_idx;
    }

    log_error("dom_comment_get_child_index: native_element not found in parent (may have been removed)");
    return -1;
}

bool dom_comment_set_content(DomComment* comment_node, const char* new_content) {
    return dom_comment_set_content(comment_node, new_content,
        dom_node_ancestor_document(comment_node));
}

bool dom_comment_set_content(DomComment* comment_node, const char* new_content,
                             DomDocument* document) {
    return new_content && dom_comment_set_content(comment_node, strview_from_cstr(new_content), document);
}

bool dom_comment_set_content(DomComment* comment_node, StrView new_content,
                             DomDocument* document) {
    if (!comment_node || !new_content.str) {
        log_error("dom_comment_set_content: invalid arguments");
        return false;
    }

    if (!comment_node->native_element) {
        log_error("dom_comment_set_content: comment not backed by Lambda");
        return false;
    }

    // disconnected comments still mutate their backing in their document's arena.
    if (!document || !dom_node_registry_owns(document, comment_node)) {
        log_error("dom_comment_set_content: missing registered document owner");
        return false;
    }

    // Create new String via MarkBuilder
    MarkEditor editor(document, EDIT_MODE_INLINE);
    String* new_s = dom_create_mutation_string(
        editor.builder(), new_content, document->input->ui_mode);
    if (!new_s) {
        log_error("dom_comment_set_content: failed to create string");
        return false;
    }
    Item new_string_item = (Item){.item = s2it(new_s)};

    // Replace or append String child in comment Element
    Item result;
    if (comment_node->native_element->length > 0) {
        // Replace existing content (child at index 0)
        result = editor.dom_replace_child(
            {.element = comment_node->native_element},
            0,  // Content is always first child
            new_string_item
        );
    } else {
        // Append content (comment was empty)
        result = editor.dom_append_child(
            {.element = comment_node->native_element},
            new_string_item
        );
    }

    if (!result.element) {
        log_error("dom_comment_set_content: failed to update content");
        return false;
    }

    // Update DomComment to point to new String
    comment_node->native_element = lam::up(result.element);
    dom_node_set_backing_source(document, comment_node, result.element);
    String* new_string = new_string_item.get_string();
    if (!new_string) {
        log_error("dom_comment_set_content: replacement string disappeared");
        return false;
    }
    comment_node->content = lam::up(new_string->chars);
    comment_node->length = new_string->len;
    log_debug("dom_comment_set_content: updated content to %zu bytes", new_content.length);
    return true;
}

DomComment* DomElement::append_comment(const char* comment_content) {
    DomElement* parent = this;
    if (!comment_content) {
        log_error("dom_element_append_comment: invalid arguments");
        return nullptr;
    }

    if (parent->is_synthetic() || !parent->doc) {
        log_error("dom_element_append_comment: parent not backed");
        return nullptr;
    }

    // Create Lambda comment Element with tag "!--"
    MarkEditor editor(parent->doc, EDIT_MODE_INLINE);
    ElementBuilder comment_elem = editor.builder()->element("!--");

    // Add content as String child
    if (strlen(comment_content) > 0) {
        Item content_item = editor.builder()->createStringItem(comment_content);
        comment_elem.child(content_item);
    }

    Item comment_item = comment_elem.final();
    if (!comment_item.element) {
        log_error("dom_element_append_comment: failed to create comment element");
        return nullptr;
    }

    // Append to parent Element's children
    Item result = editor.dom_append_child(
        {.element = dom_element_to_element(parent)},
        comment_item
    );

    if (!result.element) {
        log_error("dom_element_append_comment: failed to append");
        return nullptr;
    }

    if (result.element != dom_element_to_element(parent)) {
        log_error("dom_element_append_comment: inline editor changed backing identity");
        return nullptr;
    }

    // UI relinking already created the comment wrapper; keep that identity.
    DomComment* comment_node = parent->doc->input->ui_mode
        ? (parent->last_child ? parent->last_child->as_comment() : nullptr)
        : DomComment::create(comment_item.element, parent);

    if (!comment_node || comment_node->native_element != comment_item.element) {
        log_error("dom_element_append_comment: failed to create DomComment");
        return nullptr;
    }

    // Add to DOM sibling chain (skip in ui_mode: MarkEditor's dom_relink_children already linked)
    if (!parent->doc->input->ui_mode) {
        dom_append_to_sibling_chain(parent, comment_node);
    }

    log_debug("dom_element_append_comment: appended comment '%s'", comment_content);

    return comment_node;
}

bool dom_comment_remove(DomComment* comment_node) {
    if (!comment_node) {
        log_error("dom_comment_remove: null comment");
        return false;
    }

    DomElement* parent = (DomElement*)comment_node->parent;
    if (!comment_node->native_element || !parent || !parent->doc) {
        log_error("dom_comment_remove: comment not backed");
        return false;
    }

    // Get current child index
    int64_t child_idx = dom_backed_node_index(parent, comment_node);
    if (child_idx < 0) {
        int nested = dom_remove_nested_backed_child(parent, comment_node);
        if (nested) return nested > 0;
        log_error("dom_comment_remove: failed to get child index");
        return false;
    }

    // Remove from Lambda parent Element's children array
    MarkEditor editor(parent->doc, EDIT_MODE_INLINE);
    Item result = editor.dom_delete_child(
        {.element = dom_element_to_element(parent)},
        child_idx
    );

    if (!result.element) {
        log_error("dom_comment_remove: failed to delete child");
        return false;
    }

    if (result.element != dom_element_to_element(parent)) {
        log_error("dom_comment_remove: inline editor changed backing identity");
        return false;
    }

    // relinking preserves DOM-only survivors; explicitly unlink the deleted wrapper.
    if (!parent->remove_child(comment_node)) return false;
    comment_node->native_element = nullptr;
    log_debug("dom_comment_remove: removed comment at index %lld", child_idx);
    return true;
}

const char* dom_comment_get_content(DomComment* comment_node) {
    return comment_node ? comment_node->content : NULL;
}

// ============================================================================
// Helper Functions for DOM Tree Building
// ============================================================================

/**
 * Extract string attribute from Lambda Element
 * Returns attribute value or nullptr if not found
 */
static Item extract_element_attribute_item(Element* elem, const char* attr_name) {
    if (!elem || !attr_name) return ItemNull;
    // XML stores (namespace, local); DOM and SVG ask with the lexical QName.
    const ShapeEntry* field = markup_attribute_field((TypeMap*)elem->type, attr_name);
    return field ? map_shape_field_to_item(elem->data, field) : ItemNull;
}

const char* extract_element_attribute(Element* elem, const char* attr_name, Arena* arena) {
    (void)arena;
    Item value = extract_element_attribute_item(elem, attr_name);
    String* string_value = value.get_safe_string();
    return string_value ? string_value->chars : nullptr;
}

// ============================================================================
// Element-to-DOM map: Lambda Element* → DomElement*
// Used for incremental DOM rebuild (Phase 12)
// ============================================================================

typedef struct ElementDomMapEntry {
    Element* element;       // key: Lambda Element pointer
    DomElement* dom_elem;   // value: corresponding DomElement
} ElementDomMapEntry;
typedef TypedHashMap<ElementDomMapEntry,
    HashMapPointerMemberKeyOps<ElementDomMapEntry, &ElementDomMapEntry::element>>
    ElementDomMap;

HashMap* element_dom_map_create(void) {
    return ElementDomMap::create(64);
}


void element_dom_map_insert(HashMap* map, Element* elem, DomElement* dom_elem) {
    if (!map || !elem || !dom_elem) return;
    ElementDomMapEntry entry;
    entry.element = elem;
    entry.dom_elem = dom_elem;
    ElementDomMap::set(map, entry);
}

DomElement* element_dom_map_lookup(HashMap* map, Element* elem) {
    if (!map || !elem) return nullptr;
    ElementDomMapEntry key;
    key.element = elem;
    key.dom_elem = nullptr;
    const ElementDomMapEntry* found = ElementDomMap::get(map, key);
    return found ? found->dom_elem : nullptr;
}

void element_dom_map_remove(HashMap* map, Element* elem) {
    if (!map || !elem) return;
    ElementDomMapEntry key = {.element = elem, .dom_elem = nullptr};
    ElementDomMap::erase(map, key);
}

void dom_rebind_render_element(DomDocument* doc, Element* previous, Element* current) {
    if (!doc || !doc->element_dom_map || previous == current) return;
    DomElement* node = element_dom_map_lookup(doc->element_dom_map, previous);
    if (node && dom_element_render_source(node) == previous) {
        element_dom_map_remove(doc->element_dom_map, previous);
        dom_node_set_backing_source(doc, node, current);
        element_dom_map_insert(doc->element_dom_map, current, node);
    }
}

void dom_rebind_equal_render_result(DomDocument* doc, Item previous, Item current) {
    // RAW_ITEM_EQ_OK: unchanged evaluator addresses need no identity handoff.
    if (!doc || !doc->element_dom_map || previous.item == current.item) return;
    TypeId kind = get_type_id(previous);
    if (kind != get_type_id(current)) return;
    if (kind == LMD_TYPE_ELEMENT) {
        // a no-op rerender still replaces evaluator identities (D5.5.3).
        dom_rebind_render_element(doc, previous.element, current.element);
    } else if (kind != LMD_TYPE_ARRAY) {
        return;
    }
    List* before = (List*)previous.array;
    List* after = (List*)current.array;
    if (!before || !after || before->length != after->length) return;
    for (int64_t i = 0; i < before->length; i++)
        dom_rebind_equal_render_result(doc, before->items[i], after->items[i]);
}

static thread_local int g_dom_build_depth = 0;

static bool dom_element_has_embedded_storage(DomDocument* doc, Element* elem) {
    if (!doc || !elem || doc->page_kind != DOM_PAGE_KIND_HTML) return false;
    DomElement* storage = element_to_dom_element(elem);
    return dom_document_owns_node_storage(doc, storage) &&
        storage->node_type == DOM_NODE_ELEMENT && (!storage->doc || storage->doc == doc);
}

DomParsedChildren dom_parsed_children(DomDocument* doc, Element* parent) {
    if (doc && doc->js.has_shadow_roots && dom_element_has_embedded_storage(doc, parent)) {
        DomElement* host = element_to_dom_element(parent);
        DomElement* root = host->shadow_root_element();
        const ShadowStyle* state = root ? root->shadow_style() : nullptr;
        if (state && state->source_position > 0) {
            int64_t position = state->source_position - 1;
            return {parent, dom_element_to_element(root),
                position < parent->length ? position : parent->length};
        }
    }
    return {parent, nullptr, 0};
}

static void dom_move_source_occurrence(DomNode* node, DomElement* parent) {
    if (node && parent && node->parent && node->parent != parent)
        node->parent->remove_child(node);
}

struct DomBuildDepthGuard {
    DomBuildDepthGuard() { g_dom_build_depth++; }
    ~DomBuildDepthGuard() { g_dom_build_depth--; }
};

static DomElement* build_dom_tree_from_element_impl(Element* elem, Element* source,
        DomDocument* doc, DomElement* parent, bool copied_for_view, bool link_parent = true);

static bool dom_build_content_occurrence(Item* slot, Item source, DomDocument* doc,
        DomElement* parent, int depth, bool copied_for_view) {
    if (depth > MAX_DOM_BUILD_DEPTH) return false;
    Item child = *slot;
    TypeId type = get_type_id(child);
    if (type == LMD_TYPE_ELEMENT) {
        Element* value = child.element;
        if (!value || !value->type) return false;
        const char* tag = ((TypeElmt*)value->type)->name.str;
        if (dom_is_comment_tag(tag)) {
            DomComment* comment = DomComment::create(value, parent);
            if (comment) dom_append_to_sibling_chain(parent, comment);
            return comment != nullptr;
        }
        // MarkBuilder already copied the whole graph; retain each evaluator source alongside it.
        DomElement* occurrence = build_dom_tree_from_element_impl(value, source.element, doc, parent, copied_for_view);
        // DOM readers must observe descendant edits through the mutable occurrence graph.
        if (occurrence && doc->input && (copied_for_view || doc->input->ui_mode))
            *slot = {.element = dom_element_to_element(occurrence)};
        return true;  // declarations intentionally produce no layout element
    }
    if (type == LMD_TYPE_STRING) {
        String* text = child.get_string();
        if (!text || !text->len) return true;
        // UI list insertion has already copied the text into its own occurrence.
        // Register that allocation so retirement can recycle the inline string.
        DomText* occurrence = (doc->page_kind == DOM_PAGE_KIND_HTML ||
                (copied_for_view && doc->input && doc->input->ui_mode))
            ? dom_text_from_fat_string(doc, text) : nullptr;
        if (occurrence) dom_move_source_occurrence(occurrence, parent);
        else occurrence = DomText::create(text, parent);
        if (occurrence) dom_append_to_sibling_chain(parent, occurrence);
        return occurrence != nullptr;
    }
    if (type == LMD_TYPE_SYMBOL) {
        Symbol* symbol = child.get_symbol();
        if (!symbol || !symbol->len) return true;
        DomText* occurrence = DomText::create_symbol(symbol->chars, symbol->len, parent);
        if (occurrence) dom_append_to_sibling_chain(parent, occurrence);
        return occurrence != nullptr;
    }
    if (type == LMD_TYPE_ARRAY) {
        Array* items = child.array;
        if (!items || (items->length > 0 && !items->items)) return false;
        for (int64_t index = 0; index < items->length; index++) {
            if (!dom_build_content_occurrence(&items->items[index], source.array->items[index],
                    doc, parent, depth + 1, copied_for_view)) return false;
        }
    }
    return true;
}

static Element* dom_declarative_shadow_template(Element* marker) {
    if (!marker || marker->length != 1 || !marker->items ||
        get_type_id(marker->items[0]) != LMD_TYPE_ELEMENT) return nullptr;
    Element* value = marker->items[0].element;
    return value && value->type && html5_element_tag_id(value) == MARKUP_NAME_TEMPLATE ? value : nullptr;
}

static bool dom_build_declarative_shadow(DomElement* host, Element* marker,
        Element* source_marker, int64_t source_position, bool copied_for_view) {
    Element* declaration = dom_declarative_shadow_template(marker);
    Element* source = dom_declarative_shadow_template(source_marker);
    if (!declaration || !source || declaration->length != source->length ||
        (declaration->length && (!declaration->items || !source->items))) return false;
    const char* mode = extract_element_attribute(declaration, "shadowrootmode", nullptr);
    const char* assignment = extract_element_attribute(declaration, "shadowrootslotassignment", nullptr);
    DomShadowInit options = {
        mode && str_ieq_cstr(mode, "closed"),
        declaration->has_attr("shadowrootdelegatesfocus"),
        assignment && str_ieq_cstr(assignment, "manual"),
        declaration->has_attr("shadowrootclonable"),
        declaration->has_attr("shadowrootserializable"),
        true,
    };
    DomElement* root = dom_attach_shadow_root(host, options);
    if (!root) return false;
    root->shadow_style()->source_position = source_position + 1;
    Element* backing = dom_element_to_element(root);
    for (int64_t i = 0; i < declaration->length; i++)
        array_append(backing, declaration->items[i], host->doc->input->pool, host->doc->input->arena);
    if (backing->length != declaration->length) return false;
    for (int64_t i = 0; i < backing->length; i++) {
        if (!dom_build_content_occurrence(&backing->items[i], source->items[i],
                host->doc, root, 0, copied_for_view)) return false;
    }
    return true;
}

static DomElement* build_dom_tree_with_parent(Element* elem, DomDocument* doc,
                                               DomElement* parent, bool link_parent,
                                               bool retain_source = true) {
    if (!elem || !doc) return nullptr;
    Element* source = elem;
    bool copied_for_view = false;
    // a native-only document has node storage but no Mark allocation owner.
    // It can wrap caller-retained markup, never a temporary fragment or UI copy.
    bool has_owner = doc->input && doc->input->pool && doc->input->arena;
    if (!has_owner && (!retain_source || (doc->input && doc->input->ui_mode))) return nullptr;
    if (has_owner && (!retain_source ||
            !(doc->page_kind == DOM_PAGE_KIND_HTML && dom_element_has_embedded_storage(doc, elem)))) {
        // copy each occurrence's content while retaining its source mapping (D5.5.2/D5.5.3).
        MarkBuilder builder(doc->input);
        Item copied = builder.deep_copy_for_dom({.element = elem}, doc);
        if (get_type_id(copied) != LMD_TYPE_ELEMENT) return nullptr;
        elem = copied.element;
        copied_for_view = true;
        // Imperative parser fragments have no template identity. The copied
        // occurrence alone survives the parser's scratch Input (D5.5.3).
        if (!retain_source) source = elem;
    }
    return build_dom_tree_from_element_impl(elem, source, doc, parent, copied_for_view, link_parent);
}

DomElement* build_dom_tree_from_element(Element* elem, DomDocument* doc, DomElement* parent) {
    return build_dom_tree_with_parent(elem, doc, parent, true);
}

DomElement* build_dom_tree_from_element_detached(Element* elem, DomDocument* doc,
                                                 DomElement* namespace_parent, bool retain_source) {
    return build_dom_tree_with_parent(elem, doc, namespace_parent, false, retain_source);
}

static DomElement* build_dom_tree_from_element_impl(Element* elem, Element* source,
        DomDocument* doc, DomElement* parent, bool copied_for_view, bool link_parent) {
    if (!elem || !doc) {
        log_debug("build_dom_tree_from_element: Invalid arguments\n");
        return nullptr;
    }
    if (g_dom_build_depth > MAX_DOM_BUILD_DEPTH) {
        return nullptr;
    }
    DomBuildDepthGuard depth_guard;

    // Get element type and tag name
    TypeElmt* type = (TypeElmt*)elem->type;
    if (!type) return nullptr;

    const char* tag_name = type->name.str;
    log_debug("build element: <%s> (parent: %s), elem->length=%lld", tag_name,
              parent ? parent->tag_name() : "none", (long long)elem->length);

    // Skip comments and DOCTYPE - they will be created as DomComment nodes below
    // HTML5 parser uses "#comment", CSS/older parsers use "!--"
    if (dom_is_comment_tag(tag_name)) {
        return nullptr;  // Not a layout element, processed as child below
    }

    // Skip XML declarations
    if (strncmp(tag_name, "?", 1) == 0) {
        return nullptr;  // Skip XML declarations
    }

    // Script elements stay in the DOM even though the UA display default is
    // `none`; page libraries query them for their loading URL and metadata.

    // The render map is another observer even when the source's COW bit is clear.
    // Keep pure render values separate from mutable/recyclable DOM occurrences (S12.1.3).
    DomElement* dom_elem;
    // only parsed HTML or a known view copy proves the allocation includes DOM storage.
    if (copied_for_view || dom_element_has_embedded_storage(doc, elem)) {
        dom_elem = element_to_dom_element(elem);
        dom_move_source_occurrence(dom_elem, parent);
        dom_elem = DomElement::create_in(dom_elem, doc, tag_name, elem);
    } else {
        dom_elem = DomElement::create(doc, tag_name, elem);
    }
    if (!dom_elem) return nullptr;
    if (copied_for_view) dom_elem->node_flags |= DOM_NODE_FLAG_OWNS_MARK_BUFFERS;
    // event dispatch and incremental rebuilds still address the evaluator's result.
    if (source != elem) dom_node_set_backing_source(doc, dom_elem, source);

    // The HTML tree builder creates a direct form child while in table mode
    // solely to retain the form-owner pointer. Chromium keeps that node out of
    // the rendering tree unless an author display rule makes it renderable.
    if (doc->page_kind == DOM_PAGE_KIND_HTML && parent &&
            str_ieq_cstr(tag_name, "form") && parent->tag() == MARKUP_NAME_TABLE) {
        dom_elem->set_parser_inserted_table_form(true);
    }

    // populate element-to-DOM map if available (for incremental rebuild)
    if (doc->element_dom_map) {
        element_dom_map_insert(doc->element_dom_map, source, dom_elem);
    }

    // Extract source line number if tracked during HTML5 parsing
    ConstItem sl_attr = elem->get_attr("__source_line");
    if (((Item*)&sl_attr)->_type_id == LMD_TYPE_INT) {
        dom_elem->source_line = (int)((Item*)&sl_attr)->int_val;
    }

    // DomElement::create_in snapshots id/class exactly once. Repeating that
    // work here used to overwrite the first id allocation and duplicate class
    // payloads for every parsed element.

    // Parse and apply inline style attribute
    const char* style_value = extract_element_attribute(elem, "style", nullptr);
    if (style_value) {
        dom_element_apply_inline_style(dom_elem, style_value);
    }

    // extract rowspan and colspan attributes for table cells (td, th)
    if (str_ieq_cstr(tag_name, "td") || str_ieq_cstr(tag_name, "th")) {
        const char* rowspan_value = extract_element_attribute(elem, "rowspan", nullptr);
        if (rowspan_value) {
            dom_elem->set_attribute("rowspan", rowspan_value);
        }

        const char* colspan_value = extract_element_attribute(elem, "colspan", nullptr);
        if (colspan_value) {
            dom_elem->set_attribute("colspan", colspan_value);
        }
    }

    // Store href for anchor and area elements; selector matching derives :link
    // from attributes when no StateStore resolver is installed.
    if (str_ieq_cstr(tag_name, "a") || str_ieq_cstr(tag_name, "area")) {
        const char* href_value = extract_element_attribute(elem, "href", nullptr);
        if (href_value && strlen(href_value) > 0) {
            dom_elem->set_attribute("href", href_value);
        }
    }

    // Store form attributes; selector matching derives static pseudo-class
    // defaults from attributes before StateStore-backed view state exists.
    if (str_ieq_cstr(tag_name, "input")) {
        const char* type_value = extract_element_attribute(elem, "type", nullptr);
        const char* name_value = extract_element_attribute(elem, "name", nullptr);
        const char* ph_value = extract_element_attribute(elem, "placeholder", nullptr);
        const char* val_attr = extract_element_attribute(elem, "value", nullptr);
        // Store the type attribute for later use
        if (type_value) {
            dom_elem->set_attribute("type", type_value);
        }
        // Store the name attribute for radio button grouping
        if (name_value) {
            dom_elem->set_attribute("name", name_value);
        }
        if (elem->has_attr("checked")) {
            dom_elem->set_attribute("checked", "checked");
        }
        if (elem->has_attr("disabled")) {
            dom_elem->set_attribute("disabled", "disabled");
        }
        if (elem->has_attr("required")) {
            dom_elem->set_attribute("required", "required");
        }
        if (elem->has_attr("readonly")) {
            dom_elem->set_attribute("readonly", "readonly");
        }
        if (ph_value) {
            dom_elem->set_attribute("placeholder", ph_value);
        }
        if (val_attr) {
            dom_elem->set_attribute("value", val_attr);
        }
    }
    // :disabled also applies to <select>, <textarea>, <button>, <optgroup>, <option>,
    // <fieldset> per HTML spec: https://html.spec.whatwg.org/#selector-disabled
    else if (str_ieq_cstr(tag_name, "select") ||
             str_ieq_cstr(tag_name, "textarea") ||
             str_ieq_cstr(tag_name, "button") ||
             str_ieq_cstr(tag_name, "optgroup") ||
             str_ieq_cstr(tag_name, "option") ||
             str_ieq_cstr(tag_name, "fieldset")) {
        const char* ph_value = extract_element_attribute(elem, "placeholder", nullptr);
        const char* val_attr = extract_element_attribute(elem, "value", nullptr);
        if (elem->has_attr("disabled")) {
            dom_elem->set_attribute("disabled", "disabled");
        }
        if (elem->has_attr("selected")) {
            dom_elem->set_attribute("selected", "selected");
        }
        if (elem->has_attr("required")) {
            dom_elem->set_attribute("required", "required");
        }
        if (elem->has_attr("readonly")) {
            dom_elem->set_attribute("readonly", "readonly");
        }
        if (ph_value) {
            dom_elem->set_attribute("placeholder", ph_value);
        }
        if (val_attr) {
            dom_elem->set_attribute("value", val_attr);
        }
    }

    // set parent relationship if provided
    // Use link_child since the Lambda tree already contains this element
    // (we're building DOM wrappers from existing Lambda structure)
    if (parent && link_parent) {
        parent->link_child(dom_elem);
    } else if (parent) {
        // the temporary ancestry resolves expanded names before the atomic replacement splice.
        dom_elem->parent = lam::up(parent);
    }
    struct DetachedParentScope {
        DomElement* element;
        bool detach;
        ~DetachedParentScope() { if (detach) element->parent = nullptr; }
    } parent_scope = {dom_elem, parent && !link_parent};
    if (!dom_element_stored_attribute(dom_elem, "__lambda_ns_uri")) {
        // generated nodes have immutable expanded names too; repeated layout must not rewalk ancestry.
        dom_element_set_namespace_identity(dom_elem, dom_element_namespace_uri(dom_elem), dom_elem->local_name());
        if (doc->xml_document) dom_element_record_all_attributes(dom_elem);
    }

    Element* backing = dom_element_to_element(dom_elem);
    if (backing->length > 0 && !backing->items) return nullptr;
    int64_t shadow_index = -1;
    for (int64_t index = 0; index < backing->length; index++) {
        Item child = backing->items[index];
        if (doc->page_kind == DOM_PAGE_KIND_HTML && get_type_id(child) == LMD_TYPE_ELEMENT &&
            child.element && child.element->type &&
            strcmp(html5_element_tag(child.element), HTML5_DECLARATIVE_SHADOW_TAG) == 0) {
            if (!dom_build_declarative_shadow(dom_elem, child.element, source->items[index].element,
                    index, copied_for_view)) return nullptr;
            shadow_index = index;
            continue;
        }
        if (!dom_build_content_occurrence(&backing->items[index], source->items[index],
                doc, dom_elem, 0, copied_for_view)) return nullptr;
    }
    if (shadow_index >= 0) {
        // remove the parser marker before publishing the light-tree backing.
        Item* slot = backing->items + shadow_index;
        memmove(slot, slot + 1, (backing->length - shadow_index - 1) * sizeof(Item));
        backing->items[--backing->length] = ItemNull;
    }

    return dom_elem;
}
