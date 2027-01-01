#include "zip_archive.hpp"
#include "lib/endian.h"
#include "lib/log.h"
#include "lib/memtrack.h"
#include "lib/str.h"
#include "lib/utf.h"

#include <limits.h>
#include <stdarg.h>
#include <zlib.h>

static constexpr uint32_t ZIP_NO_ENTRY = UINT32_MAX;
static constexpr uint32_t ZIP_LOCAL = 0x04034b50;
static constexpr uint32_t ZIP_CENTRAL = 0x02014b50;
static constexpr uint32_t ZIP_END = 0x06054b50;
static constexpr uint32_t ZIP64_END = 0x06064b50;
static constexpr uint32_t ZIP64_LOCATOR = 0x07064b50;
static constexpr uint32_t ZIP_DESCRIPTOR = 0x08074b50;

static bool zip_fail(ZipError* error, const char* format, ...) {
    if (error) {
        va_list args;
        va_start(args, format);
        vsnprintf(error->message, sizeof(error->message), format, args);
        va_end(args);
        log_debug("ZIP_FAILURE: %s", error->message);
    }
    return false;
}



static uint32_t zip_crc(const uint8_t* bytes, size_t length) {
    uLong crc = crc32(0L, Z_NULL, 0);
    while (length) {
        uInt chunk = length > UINT_MAX ? UINT_MAX : (uInt)length;
        crc = crc32(crc, bytes, chunk);
        bytes += chunk;
        length -= chunk;
    }
    return (uint32_t)crc;
}

bool zip_source_expected(const char* name, const void* bytes, size_t length) {
    const uint8_t* data = (const uint8_t*)bytes;
    if (length >= 4 && data && (read_le32(data) == ZIP_LOCAL ||
            read_le32(data) == ZIP_END || read_le32(data) == ZIP64_END)) return true;
    const char* extension = name ? strrchr(name, '.') : nullptr;
    static const char* const extensions[] = {
        ".zip", ".docx", ".docm", ".xlsx", ".xlsm", ".pptx", ".pptm",
        ".epub", ".jar", ".war", ".odt", ".ods", ".odp", nullptr
    };
    for (size_t i = 0; extension && extensions[i]; i++) {
        if (str_icmp_cstr(extension, extensions[i]) == 0) return true;
    }
    return false;
}









static bool zip_decode_name(const uint8_t* raw, size_t length, uint16_t flags,
        const uint8_t* extra, size_t extra_length, StrBuf* name, ZipError* error) {
    const uint8_t* unicode = nullptr;
    size_t unicode_length = 0;
    for (size_t offset = 0; offset < extra_length;) {
        if (!archive_range(offset, 4, extra_length)) return zip_fail(error, "ZIP extra field is truncated");
        uint16_t id = read_le16(extra + offset), size = read_le16(extra + offset + 2);
        offset += 4;
        if (!archive_range(offset, size, extra_length)) return zip_fail(error, "ZIP extra field is truncated");
        if (id == 0x7075 && size >= 5 && extra[offset] == 1 &&
                read_le32(extra + offset + 1) == zip_crc(raw, length)) {
            if (unicode) return zip_fail(error, "ZIP Unicode name field is duplicated");
            unicode = extra + offset + 5;
            unicode_length = size - 5;
        }
        offset += size;
    }
    if (flags & 0x0800) {
        if (!utf8_valid((const char*)raw, length)) return zip_fail(error, "ZIP entry name is invalid UTF-8");
        if (unicode && (unicode_length != length || memcmp(unicode, raw, length))) {
            return zip_fail(error, "ZIP Unicode entry names disagree");
        }
        strbuf_append_str_n(name, (const char*)raw, length);
    } else if (unicode) {
        if (!utf8_valid((const char*)unicode, unicode_length)) return zip_fail(error, "ZIP Unicode name is invalid UTF-8");
        strbuf_append_str_n(name, (const char*)unicode, unicode_length);
    } else {
        // APPNOTE's legacy CP437 names are independent of locale and iconv availability.
        static const uint16_t cp437_high[] = {
            0x00c7, 0x00fc, 0x00e9, 0x00e2, 0x00e4, 0x00e0, 0x00e5, 0x00e7,
            0x00ea, 0x00eb, 0x00e8, 0x00ef, 0x00ee, 0x00ec, 0x00c4, 0x00c5,
            0x00c9, 0x00e6, 0x00c6, 0x00f4, 0x00f6, 0x00f2, 0x00fb, 0x00f9,
            0x00ff, 0x00d6, 0x00dc, 0x00a2, 0x00a3, 0x00a5, 0x20a7, 0x0192,
            0x00e1, 0x00ed, 0x00f3, 0x00fa, 0x00f1, 0x00d1, 0x00aa, 0x00ba,
            0x00bf, 0x2310, 0x00ac, 0x00bd, 0x00bc, 0x00a1, 0x00ab, 0x00bb,
            0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
            0x2555, 0x2563, 0x2551, 0x2557, 0x255d, 0x255c, 0x255b, 0x2510,
            0x2514, 0x2534, 0x252c, 0x251c, 0x2500, 0x253c, 0x255e, 0x255f,
            0x255a, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256c, 0x2567,
            0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256b,
            0x256a, 0x2518, 0x250c, 0x2588, 0x2584, 0x258c, 0x2590, 0x2580,
            0x03b1, 0x00df, 0x0393, 0x03c0, 0x03a3, 0x03c3, 0x00b5, 0x03c4,
            0x03a6, 0x0398, 0x03a9, 0x03b4, 0x221e, 0x03c6, 0x03b5, 0x2229,
            0x2261, 0x00b1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00f7, 0x2248,
            0x00b0, 0x2219, 0x00b7, 0x221a, 0x207f, 0x00b2, 0x25a0, 0x00a0,
        };
        for (size_t i = 0; i < length; i++) {
            uint32_t codepoint = raw[i] < 128 ? raw[i] : cp437_high[raw[i] - 128];
            if (!strbuf_append_utf8(name, codepoint)) return zip_fail(error, "ZIP name allocation failed");
        }
    }
    return true;
}

static bool zip_extended_fields(const uint8_t* extra, size_t length,
        uint64_t* size, uint64_t* compressed, uint64_t* local, uint32_t* disk,
        bool* used_zip64, ZipError* error) {
    bool found = false;
    bool needed = *size == UINT32_MAX || *compressed == UINT32_MAX ||
        (local && *local == UINT32_MAX) || (disk && *disk == UINT16_MAX);
    for (size_t offset = 0; offset < length;) {
        if (!archive_range(offset, 4, length)) return zip_fail(error, "ZIP extra field is truncated");
        uint16_t id = read_le16(extra + offset), bytes = read_le16(extra + offset + 2);
        offset += 4;
        if (!archive_range(offset, bytes, length)) return zip_fail(error, "ZIP extra field is truncated");
        if (id == 1) {
            if (found) return zip_fail(error, "ZIP64 extra field is duplicated");
            found = true;
            *used_zip64 = true;
            size_t position = 0;
            uint64_t* fields[] = {size, compressed, local};
            for (uint64_t* field : fields) {
                if (!field || *field != UINT32_MAX) continue;
                if (!archive_range(position, 8, bytes)) return zip_fail(error, "ZIP64 extra field is truncated");
                *field = read_le64(extra + offset + position);
                position += 8;
            }
            if (disk && *disk == UINT16_MAX) {
                if (!archive_range(position, 4, bytes)) return zip_fail(error, "ZIP64 disk field is truncated");
                *disk = read_le32(extra + offset + position);
            }
        }
        offset += bytes;
    }
    return !needed || found || zip_fail(error, "ZIP64 extended information is missing");
}

static bool zip_end_directory_at(ZipArchive* archive, size_t end,
        uint64_t* count, uint64_t* directory_size, ZipError* error) {
    const uint8_t* data = archive->snapshot->data;
    if (read_le16(data + end + 4) || read_le16(data + end + 6) ||
            read_le16(data + end + 8) != read_le16(data + end + 10)) {
        return zip_fail(error, "ZIP multi-disk archives are unsupported");
    }
    *count = read_le16(data + end + 10);
    *directory_size = read_le32(data + end + 12);
    archive->central_offset = read_le32(data + end + 16);
    archive->comment_offset = end + 22;
    archive->comment_length = read_le16(data + end + 20);
    uint64_t directory_end = end;
    if (end >= 20 && read_le32(data + end - 20) == ZIP64_LOCATOR) {
        archive->zip64 = true;
        const uint8_t* locator = data + end - 20;
        uint64_t record = read_le64(locator + 8);
        if (read_le32(locator + 4) || read_le32(locator + 16) != 1 ||
                !archive_range(record, 56, end - 20) || read_le32(data + record) != ZIP64_END) {
            return zip_fail(error, "ZIP64 locator/end record is invalid or multi-disk");
        }
        uint64_t record_size = read_le64(data + record + 4);
        if (record_size < 44 || !archive_range(record + 12, record_size, end - 20) ||
                record + 12 + record_size != end - 20 ||
                read_le32(data + record + 16) || read_le32(data + record + 20) ||
                read_le64(data + record + 24) != read_le64(data + record + 32)) {
            return zip_fail(error, "ZIP64 end record is inconsistent or multi-disk");
        }
        uint64_t full_count = read_le64(data + record + 32);
        uint64_t full_size = read_le64(data + record + 40);
        uint64_t full_offset = read_le64(data + record + 48);
        if ((*count != UINT16_MAX && *count != full_count) ||
                (*directory_size != UINT32_MAX && *directory_size != full_size) ||
                (archive->central_offset != UINT32_MAX && archive->central_offset != full_offset)) {
            return zip_fail(error, "ZIP32/ZIP64 end records disagree");
        }
        *count = full_count;
        *directory_size = full_size;
        archive->central_offset = full_offset;
        directory_end = record;
    } else if (*count == UINT16_MAX || *directory_size == UINT32_MAX ||
            archive->central_offset == UINT32_MAX) {
        return zip_fail(error, "ZIP64 end record/locator is missing");
    }
    if (!archive_range(archive->central_offset, *directory_size, directory_end) ||
            archive->central_offset + *directory_size != directory_end ||
            *count > archive->budget->limits.entries ||
            *directory_size > archive->budget->limits.index_bytes ||
            *count > *directory_size / 46 || (!*count && archive->central_offset)) {
        return zip_fail(error, "ZIP central directory is invalid or exceeds its limits");
    }
    return true;
}

static bool zip_end_directory(ZipArchive* archive, uint64_t* count,
        uint64_t* directory_size, ZipError* error) {
    const uint8_t* data = archive->snapshot->data;
    size_t length = archive->snapshot->capacity;
    if (length < 22) return zip_fail(error, "ZIP end record is missing or truncated");
    size_t end = length - 22;
    size_t minimum = length > 65557 ? length - 65557 : 0;
    ZipError candidate = {};
    for (;;) {
        if (read_le32(data + end) == ZIP_END &&
                (size_t)read_le16(data + end + 20) == length - end - 22) {
            // A comment may itself contain an end signature and matching length.
            // Check its directory relationship before accepting that candidate.
            archive->zip64 = false;
            if (zip_end_directory_at(archive, end, count, directory_size, &candidate)) return true;
        }
        if (end == minimum) break;
        end--;
    }
    return zip_fail(error, "%s", candidate.message[0] ? candidate.message : "ZIP end record is missing or corrupt");
}

static bool zip_descriptor_matches(const uint8_t* data, uint64_t offset,
        uint64_t limit, const ZipEntry* entry, bool wide, uint64_t* end) {
    uint64_t size = wide ? 20 : 12;
    if (!archive_range(offset, size, limit) || read_le32(data + offset) != entry->crc) return false;
    uint64_t compressed = wide ? read_le64(data + offset + 4) : read_le32(data + offset + 4);
    uint64_t expanded = wide ? read_le64(data + offset + 12) : read_le32(data + offset + 8);
    if (compressed != entry->compressed_size || expanded != entry->size) return false;
    *end = offset + size;
    return true;
}

static bool zip_validate_local(ZipArchive* archive, ZipEntry* entry,
        const uint8_t* name, size_t name_length, ZipError* error) {
    const uint8_t* data = archive->snapshot->data;
    uint64_t offset = entry->local_offset, limit = archive->central_offset;
    if (!archive_range(offset, 30, limit) || read_le32(data + offset) != ZIP_LOCAL) {
        return zip_fail(error, "ZIP local header is missing: %s", entry->path);
    }
    const uint8_t* local = data + offset;
    uint16_t local_name = read_le16(local + 26), extra = read_le16(local + 28);
    if (!archive_range(offset + 30, (uint64_t)local_name + extra, limit) ||
            local_name != name_length || local[4] > 45 || memcmp(local + 30, name, name_length) ||
            read_le16(local + 6) != entry->flags || read_le16(local + 8) != entry->method) {
        return zip_fail(error, "ZIP central/local headers disagree: %s", entry->path);
    }
    uint64_t size = read_le32(local + 22), compressed = read_le32(local + 18);
    bool wide_descriptor = size == UINT32_MAX || compressed == UINT32_MAX;
    if (!zip_extended_fields(local + 30 + local_name, extra, &size, &compressed,
            nullptr, nullptr, &archive->zip64, error)) return false;
    uint32_t crc = read_le32(local + 14);
    if (!(entry->flags & 8) && (size != entry->size || compressed != entry->compressed_size || crc != entry->crc)) {
        return zip_fail(error, "ZIP local sizes/CRC disagree: %s", entry->path);
    }
    if ((entry->flags & 8) && ((size && size != entry->size) ||
            (compressed && compressed != entry->compressed_size) || (crc && crc != entry->crc))) {
        return zip_fail(error, "ZIP descriptor/local metadata disagree: %s", entry->path);
    }
    entry->data_offset = offset + 30 + local_name + extra;
    if (!archive_range(entry->data_offset, entry->compressed_size, limit)) {
        return zip_fail(error, "ZIP member range is out of bounds: %s", entry->path);
    }
    entry->record_end = entry->data_offset + entry->compressed_size;
    if (entry->flags & 8) {
        uint64_t descriptor = entry->record_end;
        bool wide = wide_descriptor || entry->size >= UINT32_MAX || entry->compressed_size >= UINT32_MAX;
        if (archive_range(descriptor, 4, limit) && read_le32(data + descriptor) == ZIP_DESCRIPTOR &&
                zip_descriptor_matches(data, descriptor + 4, limit, entry, wide, &entry->record_end)) return true;
        if (!zip_descriptor_matches(data, descriptor, limit, entry, wide, &entry->record_end)) {
            return zip_fail(error, "ZIP data descriptor is invalid: %s", entry->path);
        }
    }
    return true;
}


static int zip_local_order(const void* a, const void* b) {
    uint64_t left = (*(ZipEntry* const*)a)->local_offset;
    uint64_t right = (*(ZipEntry* const*)b)->local_offset;
    return left < right ? -1 : left > right;
}

static bool zip_build_index(ZipArchive* archive, ZipError* error) {
    uint64_t count = 0, directory_size = 0;
    if (!zip_end_directory(archive, &count, &directory_size, error)) return false;
    if (!archive_index_add(archive, "", ZIP_NO_ENTRY, true, error)) return false;
    const uint8_t* data = archive->snapshot->data;
    uint64_t offset = archive->central_offset;
    uint64_t end = offset + directory_size, declared = 0;
    StrBuf* name = strbuf_new();
    ArrayList* records = arraylist_new(16);
    bool ok = name && records;
    if (!ok) zip_fail(error, "ZIP index allocation failed");
    for (uint64_t index = 0; ok && index < count; index++) {
        if (!archive_range(offset, 46, end) || read_le32(data + offset) != ZIP_CENTRAL) {
            ok = zip_fail(error, "ZIP central directory entry is truncated"); break;
        }
        const uint8_t* central = data + offset;
        uint16_t name_length = read_le16(central + 28), extra_length = read_le16(central + 30);
        uint64_t record_size = 46ULL + name_length + extra_length + read_le16(central + 32);
        uint16_t flags = read_le16(central + 8), method = read_le16(central + 10);
        if (!archive_range(offset, record_size, end)) { ok = zip_fail(error, "ZIP central entry is truncated"); break; }
        if (flags & 0x2041) { ok = zip_fail(error, "ZIP encryption is unsupported"); break; }
        // APPNOTE 4.4.3.1 maps the extraction version to the low byte; the high byte is platform metadata.
        if ((flags & ~0x080e) || (method != 0 && method != 8) || central[6] > 45) {
            ok = zip_fail(error, "ZIP compression method/feature is unsupported"); break;
        }
        uint64_t size = read_le32(central + 24), compressed = read_le32(central + 20);
        uint64_t local = read_le32(central + 42);
        uint32_t disk = read_le16(central + 34);
        const uint8_t* raw_name = central + 46;
        const uint8_t* extra = raw_name + name_length;
        strbuf_reset(name);
        ok = zip_extended_fields(extra, extra_length, &size, &compressed, &local,
            &disk, &archive->zip64, error) &&
            zip_decode_name(raw_name, name_length, flags, extra, extra_length, name, error);
        if (!ok) break;
        uint32_t attributes = read_le32(central + 38);
        uint32_t mode = central[5] == 3 ? attributes >> 16 : 0;
        uint32_t file_type = mode & 0170000;
        bool directory = (name->length && name->str[name->length - 1] == '/') ||
            (attributes & 0x10) || file_type == 0040000;
        if (disk || (file_type && file_type != 0100000 && file_type != 0040000)) {
            ok = zip_fail(error, "ZIP multi-disk or special/link entries are unsupported"); break;
        }
        if ((directory && size) || (method == 0 && size != compressed) ||
                size > archive->budget->limits.member_bytes ||
                !archive_range(declared, size, archive->budget->limits.expanded_bytes)) {
            ok = zip_fail(error, "ZIP member sizes are invalid or exceed expansion limits"); break;
        }
        declared += size;
        if (!archive_normalize_name(name, archive->budget->limits, error)) { ok = false; break; }
        ZipEntry* entry = archive_index_path(archive, name, directory, error);
        if (!entry) { ok = false; break; }
        entry->explicit_directory = directory;
        entry->source_index = (uint32_t)index;
        entry->central_record_offset = offset;
        entry->central_record_size = record_size;
        entry->compressed_size = compressed;
        entry->size = size;
        entry->local_offset = local;
        entry->crc = read_le32(central + 16);
        entry->mode = mode;
        entry->dos_time = read_le32(central + 12);
        entry->method = method;
        entry->flags = flags;
        ok = zip_validate_local(archive, entry, raw_name, name_length, error) && arraylist_append(records, entry);
        offset += record_size;
    }
    if (ok && offset != end) ok = zip_fail(error, "ZIP central directory length/count disagree");
    if (ok && records->length) {
        qsort(records->data, records->length, sizeof(void*), zip_local_order);
        uint64_t previous = 0;
        for (int index = 0; ok && index < records->length; index++) {
            ZipEntry* entry = (ZipEntry*)records->data[index];
            if ((index == 0 && entry->local_offset != 0) || entry->local_offset < previous) {
                ok = zip_fail(error, "ZIP local records overlap or contain a self-extracting prefix");
            }
            previous = entry->record_end;
        }
    }
    if (ok && !archive_range(archive->budget->declared_bytes, declared,
            archive->budget->limits.expanded_bytes)) {
        ok = zip_fail(error, "ZIP nested declared expansion limit exceeded");
    }
    if (ok) archive->budget->declared_bytes += declared;
    if (name) strbuf_free(name);
    if (records) arraylist_free(records);
    return ok;
}

static bool zip_load_member(ZipArchive* archive, ZipEntry* entry, ZipError* error);

ZipArchive* zip_archive_open(const void* bytes, size_t length,
        const ZipLimits* limits, ZipBudget* parent_budget, uint32_t depth, ZipError* error) {
    ZipArchive* archive = archive_create(bytes, length, ARCHIVE_ZIP, limits, parent_budget, depth, error);
    if (!archive) return nullptr;
    archive->load_member = zip_load_member;
    if (!zip_build_index(archive, error)) {
        archive_release(archive);
        return nullptr;
    }
    log_debug("ZIP_INDEX_READY: entries=%d zip64=%d bytes=%zu", archive->entries->length - 1, archive->zip64, length);
    return archive;
}
struct ZipMemberReader {
    ZipArchive* archive;
    ZipEntry* entry;
    z_stream stream;
    size_t consumed;
    size_t produced;
    uint32_t crc;
    bool inflating;
    bool ended;
    bool failed;
};

ZipMemberReader* zip_member_open(ZipArchive* archive, uint32_t index, ZipError* error) {
    ZipEntry* entry = archive_entry(archive, index);
    if (!archive || archive->format != ARCHIVE_ZIP || !entry || !index || entry->directory || entry->size >= SIZE_MAX ||
        entry->size > archive->budget->limits.member_bytes ||
        (entry->method != 0 && entry->method != 8)) {
        zip_fail(error, "Expected a supported ZIP member file");
        return nullptr;
    }
    if (!archive_charge_expansion(archive, entry->size, error)) return nullptr;
    auto* reader = (ZipMemberReader*)mem_calloc(1, sizeof(ZipMemberReader), MEM_CAT_INPUT_OTHER);
    if (!reader) return nullptr;
    reader->archive = archive_retain(archive);
    reader->entry = entry;
    if (!reader->archive || (entry->method == 8 && inflateInit2(&reader->stream, -MAX_WBITS) != Z_OK)) {
        zip_member_close(reader);
        zip_fail(error, "ZIP member initialization failed");
        return nullptr;
    }
    reader->inflating = entry->method == 8;
    if (reader->inflating) archive->decompressions++;
    return reader;
}

void zip_member_close(ZipMemberReader* reader) {
    if (!reader) return;
    if (reader->inflating) inflateEnd(&reader->stream);
    archive_release(reader->archive);
    mem_free(reader);
}

static bool zip_member_fail(ZipMemberReader* reader, ZipError* error, const char* message) {
    reader->failed = true;
    return zip_fail(error, "%s", message);
}

bool zip_member_read(ZipMemberReader* reader, void* buffer, size_t capacity, size_t* read, ZipError* error) {
    *read = 0;
    if (!reader || reader->failed || !buffer || !capacity) return false;
    if (reader->ended) return true;
    if (capacity > UINT_MAX) capacity = UINT_MAX;
    ZipEntry* entry = reader->entry;
    const uint8_t* source = reader->archive->snapshot->data + entry->data_offset;
    const size_t remaining = (size_t)entry->size - reader->produced;
    // Permit a trailing DEFLATE end marker while detecting any excess output.
    if (capacity > remaining && remaining < UINT_MAX) capacity = remaining + 1;
    size_t count;
    bool ended;
    if (reader->inflating) {
        z_stream& stream = reader->stream;
        do {
            size_t incoming = (size_t)entry->compressed_size - reader->consumed;
            if (incoming > UINT_MAX) incoming = UINT_MAX;
            stream.next_in = (Bytef*)source + reader->consumed;
            stream.avail_in = (uInt)incoming;
            stream.next_out = (Bytef*)buffer;
            stream.avail_out = (uInt)capacity;
            int status = inflate(&stream, Z_NO_FLUSH);
            count = capacity - stream.avail_out;
            size_t progress = incoming - stream.avail_in;
            reader->consumed += progress;
            ended = status == Z_STREAM_END;
            if (!ended && (status != Z_OK || (!count && !progress)))
                return zip_member_fail(reader, error, "ZIP DEFLATE payload is truncated or corrupt");
        } while (!count && !ended);
    } else {
        count = remaining < capacity ? remaining : capacity;
        memcpy(buffer, source + reader->consumed, count);
        reader->consumed += count;
        ended = count == remaining;
    }
    if (count > remaining)
        return zip_member_fail(reader, error, "ZIP member exceeds its declared size");
    reader->produced += count;
    reader->crc = crc32(reader->crc, (const Bytef*)buffer, (uInt)count);
    if (ended && (reader->produced != entry->size || reader->consumed != entry->compressed_size ||
                  reader->crc != entry->crc))
        return zip_member_fail(reader, error, "ZIP member size or CRC mismatch");
    reader->ended = ended;
    *read = count;
    return true;
}

static bool zip_load_member(ZipArchive* archive, ZipEntry* entry, ZipError* error) {
    if (!archive_charge_expansion(archive, entry->size, error) ||
        !archive_member_allocate(archive, entry, error)) return false;
    ZipMemberReader* reader = zip_member_open(archive, entry->index, error);
    if (!reader) return false;
    size_t total = 0;
    bool ok = true;
    while (ok && !reader->ended) {
        size_t count = 0;
        ok = zip_member_read(reader, entry->payload->data + total,
            entry->payload->capacity - total, &count, error);
        total += count;
    }
    zip_member_close(reader);
    return ok;
}
ZipWriteOptions zip_default_write_options() {
    return {8, Z_DEFAULT_COMPRESSION, false, false, zip_default_limits()};
}

bool zip_append_bytes(StrBuf* out, const void* bytes, size_t size,
        uint64_t limit, ZipError* error) {
    if (!out || !archive_range(out->length, size, limit) ||
            size > SIZE_MAX - out->length - 1 ||
            !strbuf_ensure_cap(out, out->length + size + 1)) {
        return zip_fail(error, "ZIP encoded size/allocation limit exceeded");
    }
    if (size) memcpy(out->str + out->length, bytes, size);
    out->length += size;
    out->str[out->length] = 0;
    return true;
}

static bool zip_deflate_bytes(const ZipOutputEntry* entry, int level,
        StrBuf* out, uint64_t limit, ZipError* error) {
    z_stream stream = {};
    if (deflateInit2(&stream, level, Z_DEFLATED, -MAX_WBITS, 8,
            Z_DEFAULT_STRATEGY) != Z_OK) return zip_fail(error, "ZIP DEFLATE initialization failed");
    uint8_t buffer[32768];
    size_t consumed = 0;
    int result = Z_OK;
    bool ok = true;
    while (ok && result != Z_STREAM_END) {
        uInt chunk = entry->length - consumed > UINT_MAX ? UINT_MAX : (uInt)(entry->length - consumed);
        stream.next_in = (Bytef*)entry->bytes + consumed;
        stream.avail_in = chunk;
        stream.next_out = buffer;
        stream.avail_out = sizeof(buffer);
        result = deflate(&stream, consumed + chunk == entry->length ? Z_FINISH : Z_NO_FLUSH);
        consumed += chunk - stream.avail_in;
        ok = (result == Z_OK || result == Z_STREAM_END) &&
            zip_append_bytes(out, buffer, sizeof(buffer) - stream.avail_out, limit, error);
    }
    deflateEnd(&stream);
    return ok || zip_fail(error, "ZIP DEFLATE encoding failed");
}

static int zip_output_order(const void* a, const void* b) {
    return strcmp((*(ZipOutputEntry* const*)a)->path, (*(ZipOutputEntry* const*)b)->path);
}

// Unchanged members keep their validated local record and central metadata.
static bool zip_copy_original(ZipOutputEntry* source, StrBuf* out, StrBuf* central,
        const ZipLimits& limits, ZipError* error) {
    Archive* archive = source->original_archive;
    ArchiveEntry* entry = archive_entry(archive, source->original_index);
    if (!archive || archive->format != ARCHIVE_ZIP || !entry ||
            entry->record_end < entry->local_offset ||
            !archive_range(entry->local_offset, entry->record_end - entry->local_offset, archive->snapshot->capacity) ||
            !archive_range(entry->central_record_offset, entry->central_record_size, archive->snapshot->capacity))
        return zip_fail(error, "ZIP original record is unavailable");
    uint64_t offset = out->length, central_start = central->length;
    const uint8_t* bytes = archive->snapshot->data;
    if (!zip_append_bytes(out, bytes + entry->local_offset, entry->record_end - entry->local_offset, limits.archive_bytes, error) ||
            !zip_append_bytes(central, bytes + entry->central_record_offset, entry->central_record_size, limits.index_bytes, error))
        return false;
    uint8_t* record = (uint8_t*)central->str + central_start;
    if (read_le32(record + 42) != UINT32_MAX) {
        if (offset >= UINT32_MAX) return zip_fail(error, "ZIP original offset requires ZIP64");
        write_le32(record + 42, (uint32_t)offset);
        return true;
    }
    uint16_t name = read_le16(record + 28), extra = read_le16(record + 30);
    size_t at = 46 + name, end = at + extra;
    while (at + 4 <= end) {
        uint16_t id = read_le16(record + at), length = read_le16(record + at + 2);
        at += 4;
        if (at + length > end) return zip_fail(error, "ZIP original extra field is truncated");
        if (id == 1) {
            size_t position = at;
            if (read_le32(record + 24) == UINT32_MAX) position += 8;
            if (read_le32(record + 20) == UINT32_MAX) position += 8;
            if (position + 8 > at + length) return zip_fail(error, "ZIP64 original offset is missing");
            write_le64(record + position, offset);
            return true;
        }
        at += length;
    }
    return zip_fail(error, "ZIP64 original offset field is missing");
}
static int zip_original_order(const void* a, const void* b) {
    const ZipOutputEntry* left = *(ZipOutputEntry* const*)a;
    const ZipOutputEntry* right = *(ZipOutputEntry* const*)b;
    uint64_t x = left->original_archive ? archive_entry(left->original_archive, left->original_index)->source_index : UINT64_MAX;
    uint64_t y = right->original_archive ? archive_entry(right->original_archive, right->original_index)->source_index : UINT64_MAX;
    return x < y ? -1 : x > y ? 1 : strcmp(left->path, right->path);
}

bool zip_write_entries(const ArrayList* entries, const ZipWriteOptions* requested,
        StrBuf* out, ZipError* error) {
    ZipWriteOptions options = requested ? *requested : zip_default_write_options();
    if (!entries || !out || (options.method != 0 && options.method != 8) ||
            options.compression_level < -1 || options.compression_level > 9 ||
            (uint64_t)entries->length > options.limits.entries) {
        return zip_fail(error, "ZIP output options/entry count are invalid");
    }
    // Reuse the reader's normalized-name/index rules before encoding anything.
    uint8_t empty[22] = {};
    write_le32(empty, ZIP_END);
    ZipArchive* index = zip_archive_open(empty, sizeof(empty), &options.limits, nullptr, 0, error);
    StrBuf* name = strbuf_new();
    StrBuf* central = strbuf_new();
    ArrayList* ordered = arraylist_new(entries->length);
    bool ok = index && name && central && ordered;
    if (!ok) zip_fail(error, "ZIP writer allocation failed");
    uint64_t total = 0;
    for (int i = 0; ok && i < entries->length; i++) {
        ZipOutputEntry* source = (ZipOutputEntry*)entries->data[i];
        if (source && source->has_method && source->method != 0 && source->method != 8) {
            ok = zip_fail(error, "ZIP output entry compression method is invalid"); break;
        }
        if (!source || !source->path || (!source->bytes && source->length) ||
                (source->directory && source->length) ||
                ((source->mode & 0170000) && (source->mode & 0170000) != 0100000 && (source->mode & 0170000) != 0040000) ||
                source->length > options.limits.member_bytes ||
                !archive_range(total, source->length, options.limits.expanded_bytes)) {
            ok = zip_fail(error, "ZIP output member/expansion limit is invalid"); break;
        }
        total += source->length;
        strbuf_reset(name);
        strbuf_append_str(name, source->path);
        if (!str_utf8_valid(name->str, name->length) ||
                !archive_normalize_name(name, options.limits, error)) { ok = false; break; }
        ZipEntry* member = archive_index_path(index, name, source->directory, error);
        if (!member) { ok = false; break; }
        member->explicit_directory = source->directory;
        ok = arraylist_append(ordered, source);
    }
    for (int i = 0; ok && options.preserve_archive && i < ordered->length; i++) {
        ZipOutputEntry* source = (ZipOutputEntry*)ordered->data[i];
        if ((source->raw_copy && !source->original_archive) ||
                (source->original_archive && (source->original_archive != options.preserve_archive ||
                 !archive_entry(source->original_archive, source->original_index))))
            ok = zip_fail(error, "ZIP original member is invalid");
    }
    if (ok && options.preserve_archive && options.deterministic)
        ok = zip_fail(error, "ZIP preservation and deterministic output are incompatible");
    if (ok && options.preserve_archive && ordered->length > 1)
        qsort(ordered->data, ordered->length, sizeof(void*), zip_original_order);
    if (ok && options.deterministic && ordered->length > 1) {
        int start = options.root_first ? 1 : 0;
        qsort(ordered->data + start, ordered->length - start, sizeof(void*), zip_output_order);
    }
    strbuf_reset(out);
    bool wide_archive = options.force_zip64 || entries->length >= UINT16_MAX;
    for (int i = 0; ok && i < ordered->length; i++) {
        ZipOutputEntry* source = (ZipOutputEntry*)ordered->data[i];
        if (options.preserve_archive && source->original_archive &&
                source->original_archive != options.preserve_archive) {
            ok = zip_fail(error, "ZIP entries come from different source archives"); break;
        }
        if (options.preserve_archive && source->raw_copy) {
            ok = zip_copy_original(source, out, central, options.limits, error);
            if (ok && source->original_archive->zip64) wide_archive = true;
            continue;
        }
        strbuf_reset(name);
        strbuf_append_str(name, source->path);
        ok = archive_normalize_name(name, options.limits, error);
        if (!ok) break;
        if (source->directory) strbuf_append_char(name, '/');
        if (name->length > UINT16_MAX) { ok = zip_fail(error, "ZIP output name exceeds record limit"); break; }
        uint16_t method = source->directory ? 0 : (source->has_method ? source->method : options.method);
        uint32_t time = options.deterministic || !source->dos_time ? 0x00210000 : source->dos_time;
        uint32_t crc = zip_crc(source->bytes, source->length);
        uint64_t offset = out->length;
        uLong bound = method == 8 && source->length < UINT32_MAX
            ? compressBound((uLong)source->length) : 0;
        // Reserve ZIP64 before writing when even a sub-4GiB DEFLATE input
        // can exceed ZIP32; uLong may wrap on 32-bit platforms.
        bool wide = options.force_zip64 || source->length >= UINT32_MAX ||
            (method == 8 && (bound >= UINT32_MAX || bound < source->length));
        // Reserve local ZIP64 size fields before compression; patch only owned bytes.
        uint8_t local[50] = {};
        write_le32(local, ZIP_LOCAL);
        write_le16(local + 4, wide ? 45 : 20);
        write_le16(local + 6, 0x800);
        write_le16(local + 8, method);
        write_le32(local + 10, time);
        write_le32(local + 14, crc);
        write_le32(local + 18, wide ? UINT32_MAX : 0);
        write_le32(local + 22, wide ? UINT32_MAX : (uint32_t)source->length);
        write_le16(local + 26, (uint16_t)name->length);
        // A local extra field includes its own four-byte tag/length header.
        uint16_t extra_length = wide ? 20 : 0;
        unsigned padding = options.align_data_64 ? (64 - ((offset + 30 + name->length + extra_length) % 64)) % 64 : 0;
        if (padding && padding < 4) padding += 64;
        write_le16(local + 28, extra_length + padding);
        ok = zip_append_bytes(out, local, 30, options.limits.archive_bytes, error) &&
            zip_append_bytes(out, name->str, name->length, options.limits.archive_bytes, error);
        if (wide) {
            write_le16(local, 1); write_le16(local + 2, 16);
            write_le64(local + 4, source->length); write_le64(local + 12, 0);
            ok = ok && zip_append_bytes(out, local, 20, options.limits.archive_bytes, error);
        }
        if (padding) {
            uint8_t pad[68] = {};
            write_le16(pad, 0x1986);
            write_le16(pad + 2, padding - 4);
            ok = ok && zip_append_bytes(out, pad, padding, options.limits.archive_bytes, error);
        }
        uint64_t start = out->length;
        ok = ok && (method == 0
            ? zip_append_bytes(out, source->bytes, source->length, options.limits.archive_bytes, error)
            : zip_deflate_bytes(source, options.compression_level, out, options.limits.archive_bytes, error));
        if (!ok) break;
        uint64_t compressed = out->length - start;
        if (!wide && compressed >= UINT32_MAX) { ok = zip_fail(error, "ZIP compressed member requires ZIP64"); break; }
        if (wide) write_le64((uint8_t*)out->str + offset + 30 + name->length + 12, compressed);
        else write_le32((uint8_t*)out->str + offset + 18, (uint32_t)compressed);
        bool wide_offset = options.force_zip64 || offset >= UINT32_MAX;
        uint16_t extra = (wide || wide_offset) ? 4 + (wide ? 16 : 0) + (wide_offset ? 8 : 0) : 0;
        uint8_t record[78] = {};
        write_le32(record, ZIP_CENTRAL);
        write_le16(record + 4, 0x032d);
        write_le16(record + 6, (wide || wide_offset) ? 45 : 20);
        write_le16(record + 8, 0x800);
        write_le16(record + 10, method);
        write_le32(record + 12, time); write_le32(record + 16, crc);
        write_le32(record + 20, wide ? UINT32_MAX : (uint32_t)compressed);
        write_le32(record + 24, wide ? UINT32_MAX : (uint32_t)source->length);
        write_le16(record + 28, (uint16_t)name->length); write_le16(record + 30, extra);
        uint32_t mode = source->mode ? source->mode : (source->directory ? 0040755 : 0100644);
        write_le32(record + 38, (mode << 16) | (source->directory ? 0x10 : 0));
        write_le32(record + 42, wide_offset ? UINT32_MAX : (uint32_t)offset);
        ok = zip_append_bytes(central, record, 46, options.limits.index_bytes, error) &&
            zip_append_bytes(central, name->str, name->length, options.limits.index_bytes, error);
        if (extra) {
            memset(record, 0, sizeof(record));
            write_le16(record, 1); write_le16(record + 2, extra - 4);
            size_t at = 4;
            if (wide) { write_le64(record + at, source->length); write_le64(record + at + 8, compressed); at += 16; }
            if (wide_offset) write_le64(record + at, offset);
            ok = ok && zip_append_bytes(central, record, extra, options.limits.index_bytes, error);
        }
        wide_archive = wide_archive || wide || wide_offset;
    }
    uint64_t central_offset = out->length;
    ok = ok && zip_append_bytes(out, central ? central->str : nullptr, central ? central->length : 0, options.limits.archive_bytes, error);
    wide_archive = wide_archive || central_offset >= UINT32_MAX || (central && central->length >= UINT32_MAX);
    if (ok && wide_archive) {
        uint8_t record[76] = {};
        write_le32(record, ZIP64_END); write_le64(record + 4, 44);
        write_le16(record + 12, 45); write_le16(record + 14, 45);
        write_le64(record + 24, entries->length); write_le64(record + 32, entries->length);
        write_le64(record + 40, central->length); write_le64(record + 48, central_offset);
        write_le32(record + 56, ZIP64_LOCATOR); write_le64(record + 64, out->length);
        write_le32(record + 72, 1);
        ok = zip_append_bytes(out, record, sizeof(record), options.limits.archive_bytes, error);
    }
    if (ok) {
        uint8_t end[22] = {};
        write_le32(end, ZIP_END);
        write_le16(end + 8, wide_archive ? UINT16_MAX : (uint16_t)entries->length);
        write_le16(end + 10, wide_archive ? UINT16_MAX : (uint16_t)entries->length);
        write_le32(end + 12, wide_archive ? UINT32_MAX : (uint32_t)central->length);
        write_le32(end + 16, wide_archive ? UINT32_MAX : (uint32_t)central_offset);
        uint16_t comment_length = options.preserve_archive ? options.preserve_archive->comment_length : 0;
        write_le16(end + 20, comment_length);
        ok = zip_append_bytes(out, end, sizeof(end), options.limits.archive_bytes, error);
        if (ok && comment_length)
            ok = zip_append_bytes(out, options.preserve_archive->snapshot->data + options.preserve_archive->comment_offset,
                comment_length, options.limits.archive_bytes, error);
    }
    archive_release(index);
    if (ordered) arraylist_free(ordered);
    if (central) strbuf_free(central);
    if (name) strbuf_free(name);
    if (!ok) strbuf_reset(out);
    return ok;
}
