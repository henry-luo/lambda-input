#pragma once
#include "../core/data.hpp"
#include "zip_archive.hpp"

// Shared filesystem element contract (S12.4.1v2, S14.3.1v2, D9.5.5).
extern thread_local const ZipLimits* input_zip_limits;
void input_archive(Input* input, const void* bytes, size_t length, ArchiveFormat format,
    ArchiveBudget* parent_budget = nullptr, uint32_t depth = 0);
inline void input_zip(Input* input, const void* bytes, size_t length,
        ZipBudget* parent_budget = nullptr, uint32_t depth = 0) {
    input_archive(input, bytes, length, ARCHIVE_ZIP, parent_budget, depth);
}
bool fs_node_is(Item item);
Item fs_node_content(Item node);
struct InputScriptParser;
// Resolve a parser per call so an archive never retains a runtime pointer.
typedef bool (*FsScriptParserProvider)(InputScriptParser* parser);
extern thread_local FsScriptParserProvider fs_script_parser_provider;
// a runtime may adopt a captured document or math parse into the archive's Input.
typedef bool (*FsCapturedTexParser)(Input* owner, Item source, const char* type, Item* result);
extern thread_local FsCapturedTexParser fs_captured_tex_parser;
Item fs_node_input(Item node, String* type, String* flavor,
    const InputScriptParser* script_parser = nullptr);
// deferred Script source is Input-owned; the format name is static.
Item fs_node_input_deferred(Item node, String* type, String* flavor,
    const InputScriptParser* script_parser, const char** deferred_tex_type);
Archive* fs_node_archive(Item node);
ZipMemberReader* fs_node_open_zip_member(Item node, ZipError* error);
bool fs_zip_encode(Item tree, const ZipWriteOptions* options,
    StrBuf* bytes, ZipError* error);
bool fs_zip_options(Item options, ZipLimits* limits, ZipWriteOptions* write,
    ZipError* error);

struct InputZipLimitsScope {
    const ZipLimits* previous;
    explicit InputZipLimitsScope(const ZipLimits* limits) : previous(input_zip_limits) { input_zip_limits = limits; }
    ~InputZipLimitsScope() { input_zip_limits = previous; }
};
