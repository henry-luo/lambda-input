#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct DomElement;
struct DomDocument;

#ifdef __cplusplus
extern "C" {
#endif
// Image decoding and intrinsic state are provided by the native engine.
bool dom_engine_set_image_source(struct DomElement* element, const char* source, bool* pending);
bool dom_engine_image_sizes_preserve_selection(struct DomElement* element, const char* sizes, size_t length);
// delivers ready image completions and reports whether this poll found work.
bool dom_engine_poll_snapshot_image_work(struct DomDocument* document);
bool dom_engine_image_natural_size(struct DomElement* element, int* width, int* height);
bool dom_engine_image_rendered_size(struct DomElement* element, int* width, int* height);
typedef struct DomImageRequestInfo {
    const char* source; // borrowed until this element's next source update
    uint64_t generation;
    bool pending;
    bool available;
} DomImageRequestInfo;
DomImageRequestInfo dom_engine_image_request_info(struct DomElement* element);
bool dom_engine_image_decode_request(struct DomElement* element, uint64_t generation);
#ifdef __cplusplus
}
#endif
