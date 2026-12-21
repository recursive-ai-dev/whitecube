#include "image.h"
#include "svg.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <jpeglib.h>
#include <png.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <webp/decode.h>

static void image_error(char *error, size_t size, const char *message)
{
    if (error && size) snprintf(error, size, "%s", message);
}

static bool valid_size(uint32_t width, uint32_t height)
{
    return width && height && width <= CB_IMAGE_MAX_DIMENSION &&
        height <= CB_IMAGE_MAX_DIMENSION && (uint64_t)width * height <= CB_IMAGE_MAX_PIXELS;
}

static uint32_t big_endian_u32(const unsigned char *data)
{
    return (uint32_t)data[0] << 24 | (uint32_t)data[1] << 16 |
           (uint32_t)data[2] << 8 | data[3];
}
static void premultiply_rgba(cairo_surface_t *surface,uint32_t width,uint32_t height){
    unsigned char *pixels=cairo_image_surface_get_data(surface);int stride=cairo_image_surface_get_stride(surface);
    for(uint32_t y=0;y<height;y++)for(uint32_t x=0;x<width;x++){
        unsigned char *rgba=pixels+(size_t)y*stride+(size_t)x*4;uint32_t alpha=rgba[3];
        uint32_t color=alpha<<24|((rgba[0]*alpha+127)/255)<<16|((rgba[1]*alpha+127)/255)<<8|(rgba[2]*alpha+127)/255;
        memcpy(rgba,&color,sizeof color);
    }
    cairo_surface_mark_dirty(surface);
}

static uint32_t png_chunk_crc(const unsigned char *data, size_t length)
{
    uint32_t crc = UINT32_MAX;
    while (length--) {
        crc ^= *data++;
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & (uint32_t)-(int32_t)(crc & 1));
    }
    return ~crc;
}

static bool png_envelope(const unsigned char *data, size_t length,
                         char *error, size_t error_size)
{
    if (length < 33 || png_sig_cmp(data, 0, 8) || big_endian_u32(data + 8) != 13 ||
        memcmp(data + 12, "IHDR", 4)) {
        image_error(error, error_size, "Malformed PNG header");
        return false;
    }
    if (!valid_size(big_endian_u32(data + 16), big_endian_u32(data + 20))) {
        image_error(error, error_size, "Image dimensions exceed the decoding budget");
        return false;
    }
    bool pixels = false, after_pixels = false, palette = false;
    size_t offset = 8;
    while (length - offset >= 12) {
        uint32_t size = big_endian_u32(data + offset);
        if (size > length - offset - 12) break;
        const unsigned char *type = data + offset + 4;
        for (unsigned i = 0; i < 4; i++) {
            if ((type[i] < 'A' || type[i] > 'Z') && (type[i] < 'a' || type[i] > 'z')) {
                image_error(error, error_size, "Invalid PNG chunk type");
                return false;
            }
        }
        if ((type[2] & 32) || png_chunk_crc(type, (size_t)size + 4) != big_endian_u32(type + 4 + size)) {
            image_error(error, error_size, "Invalid PNG chunk checksum or reserved bit");
            return false;
        }
        if (!memcmp(type, "acTL", 4) || !memcmp(type, "fcTL", 4) || !memcmp(type, "fdAT", 4)) {
            image_error(error, error_size, "Animated PNG is not supported");
            return false;
        }
        if (!memcmp(type, "IHDR", 4)) {
            if (offset != 8) break;
        } else if (!memcmp(type, "PLTE", 4)) {
            if (pixels || palette || !size || size > 768 || size % 3) break;
            palette = true;
        } else if (!memcmp(type, "IDAT", 4)) {
            if (after_pixels) break;
            pixels = true;
        } else if (memcmp(type, "IEND", 4) && !(type[0] & 32)) {
            image_error(error, error_size, "Unsupported critical PNG chunk");
            return false;
        }
        if (pixels && memcmp(type, "IDAT", 4)) after_pixels = true;
        offset += (size_t)size + 12;
        if (!memcmp(type, "IEND", 4)) {
            if (!size && pixels && offset == length) return true;
            break;
        }
    }
    image_error(error, error_size, "Truncated or malformed PNG chunks");
    return false;
}

static cairo_surface_t *decode_png(const unsigned char *data, size_t length,
                                    char *error, size_t error_size)
{
    if (!png_envelope(data, length, error, error_size)) return NULL;
    png_image image = {.version = PNG_IMAGE_VERSION};
    if (!png_image_begin_read_from_memory(&image, data, length) || image.warning_or_error) {
        image_error(error, error_size, "Malformed PNG data");
        png_image_free(&image);
        return NULL;
    }
    if (!valid_size(image.width, image.height)) {
        image_error(error, error_size, "Image dimensions exceed the decoding budget");
        png_image_free(&image);
        return NULL;
    }
    image.format = PNG_FORMAT_RGBA;
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                         (int)image.width, (int)image.height);
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
        image_error(error, error_size, "Cannot allocate the image surface");
        png_image_free(&image);
        cairo_surface_destroy(surface);
        return NULL;
    }
    unsigned char *pixels = cairo_image_surface_get_data(surface);
    int stride = cairo_image_surface_get_stride(surface);
    if (!png_image_finish_read(&image, NULL, pixels, stride, NULL) || image.warning_or_error) {
        image_error(error, error_size, "Truncated or malformed PNG pixels");
        png_image_free(&image);
        cairo_surface_destroy(surface);
        return NULL;
    }
    premultiply_rgba(surface,image.width,image.height);
    png_image_free(&image);
    cairo_surface_mark_dirty(surface);
    return surface;
}

struct jpeg_error {
    struct jpeg_error_mgr manager;
    jmp_buf jump;
};

struct jpeg_context {
    struct jpeg_decompress_struct codec;
    struct jpeg_error error;
    struct jpeg_progress_mgr progress;
    cairo_surface_t *surface;
    unsigned char *row;
};

static void jpeg_failure(j_common_ptr codec)
{
    struct jpeg_error *error = (struct jpeg_error *)codec->err;
    longjmp(error->jump, 1);
}

static void jpeg_message(j_common_ptr codec, int level)
{
    /* libjpeg normally repairs truncation by inserting EOI; reject warnings. */
    if (level < 0) jpeg_failure(codec);
}

static void jpeg_progress(j_common_ptr codec)
{
    struct jpeg_decompress_struct *decoder = (struct jpeg_decompress_struct *)codec;
    /* Bound pathological progressive streams as well as decoded pixels. */
    if (decoder->input_scan_number > 100) jpeg_failure(codec);
}

static void jpeg_context_free(struct jpeg_context *context)
{
    jpeg_destroy_decompress(&context->codec);
    if (context->surface) cairo_surface_destroy(context->surface);
    free(context->row);
    free(context);
}

static cairo_surface_t *decode_jpeg(const unsigned char *data, size_t length,
                                     char *error, size_t error_size)
{
    if (length < 4 || data[0] != 0xff || data[1] != 0xd8 || data[2] != 0xff) {
        image_error(error, error_size, "MIME type does not match a JPEG signature");
        return NULL;
    }
    /* Mutable state lives on the heap so longjmp cannot invalidate locals. */
    struct jpeg_context *context = calloc(1, sizeof(*context));
    if (!context) {
        image_error(error, error_size, "Cannot allocate the JPEG decoder");
        return NULL;
    }
    context->codec.err = jpeg_std_error(&context->error.manager);
    context->error.manager.error_exit = jpeg_failure;
    context->error.manager.emit_message = jpeg_message;
    if (setjmp(context->error.jump)) {
        image_error(error, error_size, "Truncated, malformed or unsupported JPEG data");
        jpeg_context_free(context);
        return NULL;
    }
    jpeg_create_decompress(&context->codec);
    context->codec.mem->max_memory_to_use = 64L * 1024L * 1024L;
    context->progress.progress_monitor = jpeg_progress;
    context->codec.progress = &context->progress;
    jpeg_mem_src(&context->codec, data, (unsigned long)length);
    if (jpeg_read_header(&context->codec, TRUE) != JPEG_HEADER_OK ||
        !valid_size(context->codec.image_width, context->codec.image_height)) {
        image_error(error, error_size, "Image dimensions exceed the decoding budget");
        jpeg_context_free(context);
        return NULL;
    }
    if (context->codec.data_precision != 8 ||
        (context->codec.jpeg_color_space != JCS_GRAYSCALE &&
         context->codec.jpeg_color_space != JCS_RGB &&
         context->codec.jpeg_color_space != JCS_YCbCr)) {
        image_error(error, error_size, "Unsupported JPEG color space or precision");
        jpeg_context_free(context);
        return NULL;
    }
    context->codec.out_color_space = JCS_RGB;
    if (!jpeg_start_decompress(&context->codec) || context->codec.output_components != 3 ||
        !valid_size(context->codec.output_width, context->codec.output_height)) {
        image_error(error, error_size, "Invalid JPEG output dimensions");
        jpeg_context_free(context);
        return NULL;
    }
    context->surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24,
        (int)context->codec.output_width, (int)context->codec.output_height);
    context->row = malloc((size_t)context->codec.output_width * 3);
    if (cairo_surface_status(context->surface) != CAIRO_STATUS_SUCCESS || !context->row) {
        image_error(error, error_size, "Cannot allocate the image surface");
        jpeg_context_free(context);
        return NULL;
    }
    unsigned char *pixels = cairo_image_surface_get_data(context->surface);
    int stride = cairo_image_surface_get_stride(context->surface);
    while (context->codec.output_scanline < context->codec.output_height) {
        size_t y = context->codec.output_scanline;
        JSAMPROW rows[] = {context->row};
        if (jpeg_read_scanlines(&context->codec, rows, 1) != 1) jpeg_failure((j_common_ptr)&context->codec);
        for (uint32_t x = 0; x < context->codec.output_width; x++) {
            unsigned char *rgb = context->row + (size_t)x * 3;
            uint32_t color = UINT32_C(0xff000000) | (uint32_t)rgb[0] << 16 |
                             (uint32_t)rgb[1] << 8 | rgb[2];
            memcpy(pixels + y * (size_t)stride + (size_t)x * 4, &color, sizeof(color));
        }
    }
    if (!jpeg_finish_decompress(&context->codec)) jpeg_failure((j_common_ptr)&context->codec);
    cairo_surface_t *surface = context->surface;
    context->surface = NULL;
    jpeg_context_free(context);
    cairo_surface_mark_dirty(surface);
    return surface;
}

static cairo_surface_t *decode_webp(const unsigned char *data,size_t length,char *error,size_t error_size){
    if(length<12||memcmp(data,"RIFF",4)||memcmp(data+8,"WEBP",4)){
        image_error(error,error_size,"Malformed WebP container");return NULL;
    }
    uint32_t riff=(uint32_t)data[4]|(uint32_t)data[5]<<8|(uint32_t)data[6]<<16|(uint32_t)data[7]<<24;
    WebPBitstreamFeatures features;
    if((uint64_t)riff+8!=length||WebPGetFeatures(data,length,&features)!=VP8_STATUS_OK){
        image_error(error,error_size,"Truncated or malformed WebP header");return NULL;
    }
    if(features.has_animation){image_error(error,error_size,"Animated WebP is not supported");return NULL;}
    if(!valid_size((uint32_t)features.width,(uint32_t)features.height)){
        image_error(error,error_size,"Image dimensions exceed the decoding budget");return NULL;
    }
    cairo_surface_t *surface=cairo_image_surface_create(CAIRO_FORMAT_ARGB32,features.width,features.height);
    if(cairo_surface_status(surface)!=CAIRO_STATUS_SUCCESS){image_error(error,error_size,"Cannot allocate the image surface");cairo_surface_destroy(surface);return NULL;}
    int stride=cairo_image_surface_get_stride(surface);unsigned char *pixels=cairo_image_surface_get_data(surface);
    if(!WebPDecodeRGBAInto(data,length,pixels,(size_t)stride*features.height,stride)){
        image_error(error,error_size,"Truncated or malformed WebP pixels");cairo_surface_destroy(surface);return NULL;
    }
    premultiply_rgba(surface,(uint32_t)features.width,(uint32_t)features.height);return surface;
}

static cairo_surface_t *decode_gif(const unsigned char *data, size_t length,
                                   char *error, size_t error_size)
{
    if (length < 14 || (memcmp(data, "GIF87a", 6) && memcmp(data, "GIF89a", 6))) {
        image_error(error, error_size, "Malformed GIF header");
        return NULL;
    }
    uint32_t screen_w = (uint32_t)data[6] | ((uint32_t)data[7] << 8);
    uint32_t screen_h = (uint32_t)data[8] | ((uint32_t)data[9] << 8);
    if (!valid_size(screen_w, screen_h)) {
        image_error(error, error_size, "GIF dimensions exceed the decoding budget");
        return NULL;
    }
    unsigned char gpacked = data[10];
    size_t pos = 13;
    const unsigned char *gct = NULL;
    size_t gct_entries = 0;
    if (gpacked & 0x80) {
        gct_entries = (size_t)1u << ((gpacked & 7u) + 1u);
        if (pos + gct_entries * 3 > length) {
            image_error(error, error_size, "Truncated GIF global color table");
            return NULL;
        }
        gct = data + pos;
        pos += gct_entries * 3;
    }
    bool has_trans = false;
    unsigned char trans_idx = 0;
    while (pos < length) {
        unsigned char intro = data[pos++];
        if (intro == 0x21) { /* Extension */
            if (pos >= length) break;
            unsigned char label = data[pos++];
            if (label == 0xF9 && pos + 5 <= length && data[pos] >= 4) {
                unsigned char gce_flags = data[pos + 1];
                has_trans = (gce_flags & 1u) != 0;
                trans_idx = data[pos + 4];
            }
            while (pos < length) {
                unsigned char sub = data[pos++];
                if (!sub) break;
                if (sub > length - pos) {
                    image_error(error, error_size, "Truncated GIF extension");
                    return NULL;
                }
                pos += sub;
            }
            continue;
        }
        if (intro == 0x3B) break; /* Trailer */
        if (intro != 0x2C) {
            image_error(error, error_size, "Malformed GIF block");
            return NULL;
        }
        if (pos + 9 > length) {
            image_error(error, error_size, "Truncated GIF image descriptor");
            return NULL;
        }
        uint32_t ix = (uint32_t)data[pos] | ((uint32_t)data[pos + 1] << 8);
        uint32_t iy = (uint32_t)data[pos + 2] | ((uint32_t)data[pos + 3] << 8);
        uint32_t iw = (uint32_t)data[pos + 4] | ((uint32_t)data[pos + 5] << 8);
        uint32_t ih = (uint32_t)data[pos + 6] | ((uint32_t)data[pos + 7] << 8);
        unsigned char ipacked = data[pos + 8];
        pos += 9;
        if (!iw || !ih || ix + iw > screen_w || iy + ih > screen_h) {
            image_error(error, error_size, "Invalid GIF frame bounds");
            return NULL;
        }
        const unsigned char *pal = gct;
        size_t pal_entries = gct_entries;
        if (ipacked & 0x80) {
            pal_entries = (size_t)1u << ((ipacked & 7u) + 1u);
            if (pos + pal_entries * 3 > length) {
                image_error(error, error_size, "Truncated GIF local color table");
                return NULL;
            }
            pal = data + pos;
            pos += pal_entries * 3;
        }
        if (!pal || !pal_entries || pos >= length) {
            image_error(error, error_size, "Missing GIF palette or LZW header");
            return NULL;
        }
        unsigned min_code = data[pos++];
        if (min_code < 2 || min_code > 8) {
            image_error(error, error_size, "Invalid GIF LZW minimum code size");
            return NULL;
        }
        /* Concatenate LZW sub-blocks. */
        size_t stream_len = 0, scan = pos;
        while (scan < length) {
            unsigned char sub = data[scan++];
            if (!sub) break;
            if (sub > length - scan) {
                image_error(error, error_size, "Truncated GIF LZW data");
                return NULL;
            }
            stream_len += sub;
            scan += sub;
        }
        unsigned char *stream = malloc(stream_len + 4);
        if (!stream) {
            image_error(error, error_size, "Cannot allocate GIF LZW buffer");
            return NULL;
        }
        size_t copied = 0;
        while (pos < length) {
            unsigned char sub = data[pos++];
            if (!sub) break;
            memcpy(stream + copied, data + pos, sub);
            copied += sub;
            pos += sub;
        }
        memset(stream + copied, 0, 4);

        size_t total_pixels = (size_t)iw * ih;
        unsigned char *indices = malloc(total_pixels);
        if (!indices) {
            free(stream);
            image_error(error, error_size, "Cannot allocate GIF pixel buffer");
            return NULL;
        }
        uint16_t prefix[4096];
        unsigned char suffix[4096], stack[4096];
        unsigned clear_code = 1u << min_code;
        unsigned eoi_code = clear_code + 1u;
        unsigned code_size = min_code + 1u;
        unsigned next_code = eoi_code + 1u;
        unsigned prev_code = UINT32_MAX;
        unsigned char first_char = 0;
        for (unsigned i = 0; i < clear_code; i++) { prefix[i] = 0; suffix[i] = (unsigned char)i; }

        size_t bit_pos = 0, total_bits = stream_len * 8, out_pos = 0;
        bool ok = true;
        while (out_pos < total_pixels && bit_pos + code_size <= total_bits) {
            size_t byte_at = bit_pos >> 3;
            uint32_t bits = (uint32_t)stream[byte_at] |
                            ((uint32_t)stream[byte_at + 1] << 8) |
                            ((uint32_t)stream[byte_at + 2] << 16);
            unsigned code = (bits >> (bit_pos & 7u)) & ((1u << code_size) - 1u);
            bit_pos += code_size;
            if (code == clear_code) {
                code_size = min_code + 1u;
                next_code = eoi_code + 1u;
                prev_code = UINT32_MAX;
                continue;
            }
            if (code == eoi_code) break;
            if (code > next_code || code >= 4096) { ok = false; break; }
            unsigned stack_top = 0, cur = code;
            if (cur == next_code) {
                if (prev_code == UINT32_MAX) { ok = false; break; }
                stack[stack_top++] = first_char;
                cur = prev_code;
            }
            while (cur >= clear_code) {
                if (stack_top >= 4096 || cur >= 4096) { ok = false; break; }
                stack[stack_top++] = suffix[cur];
                cur = prefix[cur];
            }
            if (!ok || stack_top >= 4096) { ok = false; break; }
            first_char = suffix[cur];
            stack[stack_top++] = first_char;
            while (stack_top && out_pos < total_pixels)
                indices[out_pos++] = stack[--stack_top];
            if (prev_code != UINT32_MAX && next_code < 4096) {
                prefix[next_code] = (uint16_t)prev_code;
                suffix[next_code] = first_char;
                next_code++;
                if (next_code == (1u << code_size) && code_size < 12) code_size++;
            }
            prev_code = code;
        }
        free(stream);
        if (!ok || out_pos == 0) {
            free(indices);
            image_error(error, error_size, "Malformed GIF LZW stream");
            return NULL;
        }
        while (out_pos < total_pixels) indices[out_pos++] = 0;

        cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)screen_w, (int)screen_h);
        if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
            free(indices);
            cairo_surface_destroy(surface);
            image_error(error, error_size, "Cannot allocate the GIF image surface");
            return NULL;
        }
        unsigned char *pixels = cairo_image_surface_get_data(surface);
        int stride = cairo_image_surface_get_stride(surface);
        memset(pixels, 0, (size_t)stride * screen_h);

        static const uint32_t interlace_start[4] = {0, 4, 2, 1};
        static const uint32_t interlace_step[4] = {8, 8, 4, 2};
        bool interlaced = (ipacked & 0x40) != 0;
        size_t src_row = 0;
        for (int pass = 0; pass < (interlaced ? 4 : 1); pass++) {
            uint32_t y_start = interlaced ? interlace_start[pass] : 0;
            uint32_t y_step = interlaced ? interlace_step[pass] : 1;
            for (uint32_t y = y_start; y < ih && src_row < ih; y += y_step, src_row++) {
                uint32_t dy = iy + y;
                for (uint32_t x = 0; x < iw; x++) {
                    unsigned char idx = indices[src_row * iw + x];
                    if (has_trans && idx == trans_idx) continue;
                    uint32_t color = UINT32_C(0xff000000);
                    if (idx < pal_entries) {
                        const unsigned char *rgb = pal + (size_t)idx * 3;
                        color |= ((uint32_t)rgb[0] << 16) | ((uint32_t)rgb[1] << 8) | rgb[2];
                    }
                    memcpy(pixels + (size_t)dy * stride + (size_t)(ix + x) * 4, &color, sizeof(color));
                }
            }
        }
        free(indices);
        cairo_surface_mark_dirty(surface);
        return surface;
    }
    image_error(error, error_size, "GIF contains no image frames");
    return NULL;
}

cairo_surface_t *cb_image_decode(const void *data, size_t length, const char *mime,
                                  char *error, size_t error_size)
{
    if (error && error_size) error[0] = '\0';
    if (!data || !length || length > CB_IMAGE_MAX_BYTES) {
        image_error(error, error_size, "Encoded image is empty or exceeds the 2 MiB budget");
        return NULL;
    }
    if (mime && !strcmp(mime, "image/png")) return decode_png(data, length, error, error_size);
    if (mime && !strcmp(mime, "image/jpeg")) return decode_jpeg(data, length, error, error_size);
    if (mime && !strcmp(mime, "image/webp")) return decode_webp(data, length, error, error_size);
    if (mime && !strcmp(mime, "image/gif")) return decode_gif(data, length, error, error_size);
    if (mime && !strcmp(mime, "image/svg+xml")) return cb_svg_decode(data, length, error, error_size);
    image_error(error, error_size, "Only PNG, JPEG, GIF, static WebP and static SVG are supported");
    return NULL;
}
