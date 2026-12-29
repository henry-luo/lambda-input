#include "image_internal.h"
#include "basisu/transcoder/basisu_transcoder.h"

using basist::ktx2_transcoder;

static bool ktx2_default_mapping(const ktx2_transcoder& texture, const char* key, const char* expected) {
    const auto* value = texture.find_key(key);
    return !value || !strcmp((const char*)value->data(), expected);
}

static ImageStatus ktx2_open(ImageOperation* op, const ImageSource* source, ktx2_transcoder& texture) {
    basist::ktx2_header header;
    if (source->length < sizeof(header))
        return image_fail(op, IMAGE_TRUNCATED_INPUT, "incomplete KTX2 header");
    if (source->length > UINT32_MAX)
        return image_fail(op, IMAGE_LIMIT_EXCEEDED, "KTX2 exceeds transcoder input size");
    if (!image_source_read(op, source, 0, &header, sizeof(header)))
        return op->error->code;
    if (header.m_vk_format != basist::KTX2_VK_FORMAT_UNDEFINED || header.m_pixel_depth ||
        header.m_layer_count || header.m_face_count != 1)
        return image_fail(op, IMAGE_UNSUPPORTED_FEATURE, "KTX2 requires a 2D Basis Universal texture");
    if (!image_check_dimensions(op, header.m_pixel_width, header.m_pixel_height))
        return op->error->code;

    // bound the metadata copied by the transcoder before it opens the source.
    uint64_t metadata = header.m_dfd_byte_length.get_uint64() + header.m_kvd_byte_length.get_uint64();
    uint64_t global = header.m_sgd_byte_length.get_uint64();
    size_t limit = op->context->limits.max_metadata_bytes;
    if (metadata > limit || global > limit - metadata)
        return image_fail(op, IMAGE_LIMIT_EXCEEDED, "KTX2 metadata exceeds limit");
    uint32_t scheme = header.m_supercompression_scheme;
    if (scheme == basist::KTX2_SS_BASISLZ && global < sizeof(basist::ktx2_etc1s_global_data_header))
        return image_fail(op, IMAGE_INVALID_DATA, "incomplete KTX2 BasisLZ global data");
    const uint8_t* bytes = image_source_bytes(op, source);
    if (!bytes)
        return op->error->code;
    if (!texture.init(bytes, (uint32_t)source->length))
        return image_fail(op, IMAGE_INVALID_DATA, "invalid KTX2 container");
    bool etc1s = texture.is_etc1s() && scheme == basist::KTX2_SS_BASISLZ;
    bool uastc = texture.is_uastc() && (scheme == basist::KTX2_SS_NONE || scheme == basist::KTX2_SS_ZSTANDARD);
    if ((!etc1s && !uastc) || (texture.get_dfd_flags() & 1) ||
        !ktx2_default_mapping(texture, "KTXorientation", "rd") ||
        !ktx2_default_mapping(texture, "KTXswizzle", "rgba"))
        return image_fail(op, IMAGE_UNSUPPORTED_FEATURE, "KTX2 requires the glTF ETC1S or UASTC LDR profile");
    return IMAGE_OK;
}

static bool ktx2_green_in_alpha(const ktx2_transcoder& texture) {
    return texture.is_etc1s() && texture.get_has_alpha() &&
           texture.get_dfd_channel_id1() == basist::KTX2_DF_CHANNEL_ETC1S_GGG;
}

ImageStatus image_ktx2_probe(ImageOperation* op, const ImageSource* source, ImageInfo* info) {
    ktx2_transcoder texture;
    if (ktx2_open(op, source, texture) != IMAGE_OK)
        return op->error->code;
    info->width = texture.get_width();
    info->height = texture.get_height();
    info->bit_depth = 8;
    info->has_alpha = texture.get_has_alpha() && !ktx2_green_in_alpha(texture);
    info->frame_count = info->page_count = 1;
    info->frames_known = info->pages_known = true;
    return IMAGE_OK;
}

ImageStatus image_ktx2_decode(ImageOperation* op, const ImageSource* source, const ImageDecodeOptions*,
                             ImageDecoded* result) {
    ktx2_transcoder texture;
    if (ktx2_open(op, source, texture) != IMAGE_OK)
        return op->error->code;
    uint32_t width = texture.get_width(), height = texture.get_height();
    if (texture.get_header().m_supercompression_scheme == basist::KTX2_SS_ZSTANDARD) {
        // the codec allocates its inflated level; admit only the exact size of the 4x4 block stream.
        uint64_t bytes = (uint64_t)((width + 3) / 4) * ((height + 3) / 4) * 16;
        if (texture.get_level_index()[0].m_uncompressed_byte_length.get_uint64() != bytes)
            return image_fail(op, IMAGE_INVALID_DATA, "invalid KTX2 UASTC level size");
        if (bytes > op->context->limits.max_scratch_bytes - op->scratch_bytes ||
            !memtrack_allow_allocation(nullptr, (size_t)bytes))
            return image_fail(op, IMAGE_LIMIT_EXCEEDED, "KTX2 level exceeds scratch budget");
    }
    if (image_op_cancelled(op) || !image_allocate_pixels(op, width, height, result))
        return op->error->code;
    // published once across concurrent image requests; each image owns its transcoder state.
    static const bool tables_ready = [] { basist::basisu_transcoder_init(); return true; }();
    (void)tables_ready;
    if (!texture.start_transcoding() || !texture.transcode_image_level(
            0, 0, 0, result->pixels, (uint32_t)(result->size / 4), basist::transcoder_texture_format::cTFRGBA32))
        return image_fail(op, IMAGE_INVALID_DATA, "KTX2 texture transcoding failed");
    if (ktx2_green_in_alpha(texture)) {
        // ETC1S stores its second scalar in the alpha slice; glTF samples it from green.
        for (size_t i = 0; i < result->size; i += 4) {
            result->pixels[i + 1] = result->pixels[i + 3];
            result->pixels[i + 3] = 255;
        }
    }
    return IMAGE_OK;
}
