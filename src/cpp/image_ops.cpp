#include "paths.hpp"
#include "image_ops.hpp"

#include <gif_lib.h>
#include <jpeglib.h>
#include <png.h>
#include <webp/decode.h>
#include <webp/encode.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <csetjmp>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <filesystem>
#include <fstream>
#include <vector>

#include "util.hpp"

namespace fs = std::filesystem;

namespace sakura::img {

static std::string lower_ext(const std::string& p) {
    auto dot = p.rfind('.');
    if (dot == std::string::npos) return "";
    return sakura::util::to_lower_ascii(p.substr(dot));
}

bool is_supported_image_ext(const std::string& path) {
    auto e = lower_ext(path);
    return e == ".jpg" || e == ".jpeg" || e == ".png" || e == ".webp" || e == ".gif" || e == ".bmp" || e == ".jfif";
}

std::string mime_for_ext(const std::string& path) {
    auto e = lower_ext(path);
    if (e == ".jpg" || e == ".jpeg" || e == ".jfif") return "image/jpeg";
    if (e == ".png") return "image/png";
    if (e == ".webp") return "image/webp";
    if (e == ".gif") return "image/gif";
    if (e == ".bmp") return "image/bmp";
    if (e == ".svg") return "image/svg+xml";
    if (e == ".avif") return "image/avif";
    if (e == ".html" || e == ".htm") return "text/html; charset=utf-8";
    if (e == ".css") return "text/css; charset=utf-8";
    if (e == ".js" || e == ".mjs") return "application/javascript; charset=utf-8";
    if (e == ".json") return "application/json; charset=utf-8";
    if (e == ".ico") return "image/x-icon";
    if (e == ".woff2") return "font/woff2";
    if (e == ".txt") return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

struct JpegErrMgr {
    jpeg_error_mgr pub;
    jmp_buf setjmp_buffer;
};

static void jpeg_err_exit(j_common_ptr cinfo) {
    auto* mgr = reinterpret_cast<JpegErrMgr*>(cinfo->err);
    longjmp(mgr->setjmp_buffer, 1);
}

static uint16_t read16(const uint8_t* p, bool big = false) {
    return big ? (p[0] << 8) | p[1] : (p[1] << 8) | p[0];
}

static uint32_t read32(const uint8_t* p, bool big = false) {
    if (big) return (static_cast<uint32_t>(read16(p, true)) << 16) | read16(p + 2, true);
    return (static_cast<uint32_t>(read16(p + 2)) << 16) | read16(p);
}

static int jpeg_orientation(jpeg_saved_marker_ptr marker) {
    for (; marker; marker = marker->next) {
        if (marker->data_length < 14 || std::memcmp(marker->data, "Exif\0\0", 6) != 0) continue;
        const auto* tiff = marker->data + 6;
        const size_t length = marker->data_length - 6;
        const bool big = tiff[0] == 'M' && tiff[1] == 'M';
        if (!big && !(tiff[0] == 'I' && tiff[1] == 'I')) continue;
        if (read16(tiff + 2, big) != 42) continue;
        const auto offset = read32(tiff + 4, big);
        if (offset > length - 2) continue;
        const auto count = std::min<size_t>(read16(tiff + offset, big), (length - offset - 2) / 12);
        for (size_t i = 0; i < count; ++i) {
            const auto* entry = tiff + offset + 2 + i * 12;
            if (read16(entry, big) != 0x0112 || read16(entry + 2, big) != 3 || read32(entry + 4, big) != 1) continue;
            const auto orientation = read16(entry + 8, big);
            if (orientation >= 1 && orientation <= 8) return orientation;
        }
    }
    return 1;
}

static FILE* open_image_file(const std::string& path, const char* mode) {
#ifdef _WIN32
    const auto wide = path_from_utf8(path).wstring();
    return _wfopen(wide.c_str(), *mode == 'r' ? L"rb" : L"wb");
#else
    return std::fopen(path.c_str(), mode);
#endif
}

struct FileCloser {
    void operator()(FILE* f) const {
        if (f) std::fclose(f);
    }
};

static fs::path make_unique_tmp_path(const fs::path& dst) {
    static std::atomic<uint64_t> seq{0};
    auto tmp = dst;
    tmp += ".tmp." + std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    return tmp;
}

static bool probe_jpeg(const std::string& path, ImageInfo& info) {
    FILE* fp = open_image_file(path, "rb");
    if (!fp) return false;
    jpeg_decompress_struct cinfo{};
    JpegErrMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_err_exit;
    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_decompress(&cinfo);
        std::fclose(fp);
        return false;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    jpeg_save_markers(&cinfo, JPEG_APP0 + 1, 0xffff);
    jpeg_read_header(&cinfo, TRUE);
    info.width = static_cast<int>(cinfo.image_width);
    info.height = static_cast<int>(cinfo.image_height);
    info.orientation = jpeg_orientation(cinfo.marker_list);
    info.valid = (info.width > 0 && info.height > 0);
    jpeg_destroy_decompress(&cinfo);
    std::fclose(fp);
    return info.valid;
}

static bool probe_png(const std::string& path, ImageInfo& info) {
    std::ifstream ifs(path_from_utf8(path), std::ios::binary);
    if (!ifs) return false;
    uint8_t hdr[24];
    ifs.read(reinterpret_cast<char*>(hdr), 24);
    if (ifs.gcount() < 24) return false;
    if (png_sig_cmp(hdr, 0, 8) != 0) return false;
    if (read32(hdr + 8, true) != 13 || std::memcmp(hdr + 12, "IHDR", 4) != 0) return false;
    info.width = static_cast<int>(read32(hdr + 16, true));
    info.height = static_cast<int>(read32(hdr + 20, true));
    info.valid = (info.width > 0 && info.height > 0);
    return info.valid;
}

static bool probe_webp(const std::string& path, ImageInfo& info) {
    std::ifstream ifs(path_from_utf8(path), std::ios::binary);
    if (!ifs) return false;
    uint8_t hdr[64];
    ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    auto n = static_cast<size_t>(ifs.gcount());
    if (n < 16) return false;
    int w = 0, h = 0;
    if (WebPGetInfo(hdr, n, &w, &h) && w > 0 && h > 0) {
        info.width = w;
        info.height = h;
        info.valid = true;
        return true;
    }
    return false;
}

static bool probe_gif(const std::string& path, ImageInfo& info) {
    std::ifstream ifs(path_from_utf8(path), std::ios::binary);
    if (!ifs) return false;
    uint8_t hdr[10];
    ifs.read(reinterpret_cast<char*>(hdr), 10);
    if (ifs.gcount() < 10) return false;
    if (std::memcmp(hdr, "GIF87a", 6) != 0 && std::memcmp(hdr, "GIF89a", 6) != 0) return false;
    info.width = hdr[6] | (hdr[7] << 8);
    info.height = hdr[8] | (hdr[9] << 8);
    info.valid = (info.width > 0 && info.height > 0);
    return info.valid;
}

struct BmpHeader {
    int width = 0;
    int height = 0;
    bool top_down = false;
    uint16_t bits = 0;
    uint32_t compression = 0;
    uint32_t pixels_offset = 0;
    uint32_t header_size = 0;
    uint32_t palette_size = 0;
};

static bool read_bmp_header(std::istream& input, BmpHeader& bmp) {
    uint8_t bytes[54]{};
    input.read(reinterpret_cast<char*>(bytes), 26);
    if (!input || bytes[0] != 'B' || bytes[1] != 'M') return false;
    bmp.header_size = read32(bytes + 14);
    bmp.pixels_offset = read32(bytes + 10);
    if (bmp.header_size == 12) {
        bmp.width = read16(bytes + 18);
        bmp.height = read16(bytes + 20);
        bmp.bits = read16(bytes + 24);
        return bmp.width > 0 && bmp.height > 0 && read16(bytes + 22) == 1 && bmp.pixels_offset >= 26;
    }
    if (bmp.header_size < 40 || bmp.pixels_offset < static_cast<uint64_t>(14) + bmp.header_size) return false;
    input.read(reinterpret_cast<char*>(bytes + 26), 28);
    if (!input || read16(bytes + 26) != 1) return false;
    bmp.width = static_cast<int32_t>(read32(bytes + 18));
    const auto height = static_cast<int32_t>(read32(bytes + 22));
    if (height == std::numeric_limits<int32_t>::min()) return false;
    bmp.top_down = height < 0;
    bmp.height = std::abs(height);
    bmp.bits = read16(bytes + 28);
    bmp.compression = read32(bytes + 30);
    bmp.palette_size = read32(bytes + 46);
    return bmp.width > 0 && bmp.height > 0;
}

static bool probe_bmp(const std::string& path, ImageInfo& info) {
    std::ifstream input(path_from_utf8(path), std::ios::binary);
    BmpHeader bmp;
    if (!read_bmp_header(input, bmp)) return false;
    info = {bmp.width, bmp.height, 1, true};
    return true;
}

static constexpr int kMaxImageDimension = 20000;

static bool valid_canvas(int width, int height) {
    return width > 0 && height > 0 &&
           width <= kMaxImageDimension && height <= kMaxImageDimension &&
           static_cast<uint64_t>(width) * height <= 100'000'000;
}

ImageInfo probe_image(const std::string& path) {
    std::ifstream input(path_from_utf8(path), std::ios::binary);
    if (!input) return {};
    char signature[12];
    input.read(signature, sizeof(signature));
    const std::string_view magic(signature, static_cast<size_t>(input.gcount()));
    input.close();

    ImageInfo info;
    if (magic.size() >= 8 && png_sig_cmp(reinterpret_cast<const uint8_t*>(signature), 0, 8) == 0) {
        probe_png(path, info);
    } else if (magic.size() == 12 && magic.starts_with("RIFF") && magic.substr(8) == "WEBP") {
        probe_webp(path, info);
    } else if (magic.starts_with("GIF87a") || magic.starts_with("GIF89a")) {
        probe_gif(path, info);
    } else if (magic.starts_with("BM")) {
        probe_bmp(path, info);
    } else if (magic.starts_with("\xFF\xD8")) {
        probe_jpeg(path, info);
    }
    if (info.valid && !valid_canvas(info.width, info.height)) return {};
    return info;
}

struct RgbImage {
    int w = 0;
    int h = 0;
    std::vector<uint8_t> rgb;  // 每像素 3 字节
    int orientation = 1;
};

// 约束：setjmp/longjmp 会绕过 C++ 栈展开，本函数内不得持有需析构的局部非平凡对象；RAII 资源须由外层管理。
static bool decode_jpeg_rgb_raw(FILE* fp, jpeg_decompress_struct& cinfo, JpegErrMgr& jerr,
                                RgbImage& out, int target_w) {
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_err_exit;
    if (setjmp(jerr.setjmp_buffer)) return false;
    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    jpeg_save_markers(&cinfo, JPEG_APP0 + 1, 0xffff);
    jpeg_read_header(&cinfo, TRUE);
    const int w = static_cast<int>(cinfo.image_width);
    const int h = static_cast<int>(cinfo.image_height);
    if (!valid_canvas(w, h)) return false;
    cinfo.out_color_space = JCS_RGB;
    out.orientation = jpeg_orientation(cinfo.marker_list);
    const int width = out.orientation >= 5 ? h : w;
    // 利用 libjpeg DCT 硬件级预缩放加速大图缩略图生成（按旋转后宽度判定，避免竖图与条漫被过度缩窄）
    if (target_w > 0 && width >= target_w * 2) {
        cinfo.scale_num = 1;
        if (width >= target_w * 8) cinfo.scale_denom = 8;
        else if (width >= target_w * 4) cinfo.scale_denom = 4;
        else cinfo.scale_denom = 2;
    }
    jpeg_start_decompress(&cinfo);
    out.w = static_cast<int>(cinfo.output_width);
    out.h = static_cast<int>(cinfo.output_height);
    out.rgb.resize(static_cast<size_t>(out.w) * out.h * 3);
    while (cinfo.output_scanline < cinfo.output_height) {
        uint8_t* row = out.rgb.data() + static_cast<size_t>(cinfo.output_scanline) * out.w * 3;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_decompress(&cinfo);
    return true;
}

static bool decode_jpeg_rgb(const std::string& path, RgbImage& out, int target_w) {
    std::unique_ptr<FILE, FileCloser> file(open_image_file(path, "rb"));
    if (!file) return false;
    JpegErrMgr jerr{};
    jpeg_decompress_struct cinfo{};
    std::unique_ptr<jpeg_decompress_struct, decltype(&jpeg_destroy_decompress)> decoder(&cinfo, jpeg_destroy_decompress);
    return decode_jpeg_rgb_raw(file.get(), cinfo, jerr, out, target_w);
}

struct PngReadState {
    png_structp png;
    png_infop info = nullptr;

    ~PngReadState() {
        if (png) png_destroy_read_struct(&png, &info, nullptr);
    }
};

// 约束：setjmp/longjmp 会绕过 C++ 栈展开，本函数内不得持有需析构的局部非平凡对象；PngReadState 须留在外层。
static bool read_png_info_raw(FILE* fp, png_structp png, png_infop info, int& w, int& h) {
    if (setjmp(png_jmpbuf(png))) return false;
#ifdef PNG_SET_USER_LIMITS_SUPPORTED
    png_set_user_limits(png, static_cast<png_uint_32>(kMaxImageDimension),
                        static_cast<png_uint_32>(kMaxImageDimension));
    png_set_chunk_cache_max(png, 128);
    png_set_chunk_malloc_max(png, 8 * 1024 * 1024);
#endif
    png_init_io(png, fp);
    png_set_sig_bytes(png, 8);
    png_read_info(png, info);

    w = static_cast<int>(png_get_image_width(png, info));
    h = static_cast<int>(png_get_image_height(png, info));
    int color_type = png_get_color_type(png, info);
    int bit_depth = png_get_bit_depth(png, info);
    if (!valid_canvas(w, h)) return false;
    if (bit_depth == 16) png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
    png_color_16 bg{};
    bg.red = bg.green = bg.blue = 255;
    png_set_background(png, &bg, PNG_BACKGROUND_GAMMA_SCREEN, 0, 1.0);
    png_read_update_info(png, info);
    return true;
}

// 约束：setjmp/longjmp 会绕过 C++ 栈展开，本函数内不得持有需析构的局部非平凡对象；像素与行指针缓冲须由外层持有。
static bool read_png_rows_raw(png_structp png, png_bytep* rows) {
    if (setjmp(png_jmpbuf(png))) return false;
    png_read_image(png, rows);
    return true;
}

static bool decode_png_rgb(const std::string& path, RgbImage& out) {
    std::unique_ptr<FILE, FileCloser> file(open_image_file(path, "rb"));
    if (!file) return false;
    uint8_t sig[8];
    if (std::fread(sig, 1, 8, file.get()) != 8 || png_sig_cmp(sig, 0, 8) != 0) return false;
    PngReadState state{png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr)};
    if (!state.png) return false;
    state.info = png_create_info_struct(state.png);
    if (!state.info || !read_png_info_raw(file.get(), state.png, state.info, out.w, out.h)) return false;

    const int w = out.w;
    const int h = out.h;
    if (png_get_rowbytes(state.png, state.info) != static_cast<size_t>(w) * 3) return false;
    out.rgb.resize(static_cast<size_t>(w) * h * 3);
    std::vector<png_bytep> rows(static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) rows[static_cast<size_t>(y)] = out.rgb.data() + static_cast<size_t>(y) * w * 3;
    return read_png_rows_raw(state.png, rows.data());
}

static bool decode_webp_rgb(const std::string& path, RgbImage& out, int target_w) {
    std::ifstream ifs(path_from_utf8(path), std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    auto sz = ifs.tellg();
    if (sz <= 0 || sz > 128 * 1024 * 1024) return false;
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    ifs.seekg(0);
    if (!ifs.read(reinterpret_cast<char*>(buf.data()), sz) || ifs.gcount() != sz) return false;
    WebPDecoderConfig config;
    if (!WebPInitDecoderConfig(&config)) return false;
    if (WebPGetFeatures(buf.data(), buf.size(), &config.input) != VP8_STATUS_OK) return false;
    int w = config.input.width;
    int h = config.input.height;
    if (!valid_canvas(w, h)) return false;
    // 大尺寸 WebP 直接利用 libwebp 解码期缩放，显著降低内存峰值并加速缩略图生成
    if (target_w > 0 && w >= target_w * 2) {
        int scaled_w = std::min(w, target_w * 2);
        int scaled_h = std::max(1, static_cast<int>(std::lround(static_cast<double>(h) * scaled_w / w)));
        config.options.use_scaling = 1;
        config.options.scaled_width = scaled_w;
        config.options.scaled_height = scaled_h;
        w = scaled_w;
        h = scaled_h;
    }
    config.output.colorspace = MODE_RGB;
    config.output.is_external_memory = 1;
    out.w = w;
    out.h = h;
    out.rgb.resize(static_cast<size_t>(w) * h * 3);
    config.output.u.RGBA.rgba = out.rgb.data();
    config.output.u.RGBA.stride = w * 3;
    config.output.u.RGBA.size = out.rgb.size();
    VP8StatusCode st = WebPDecode(buf.data(), buf.size(), &config);
    WebPFreeDecBuffer(&config.output);
    return st == VP8_STATUS_OK;
}

static bool decode_bmp_rgb(const std::string& path, RgbImage& out) {
    std::ifstream input(path_from_utf8(path), std::ios::binary);
    BmpHeader bmp;
    if (!read_bmp_header(input, bmp) || !valid_canvas(bmp.width, bmp.height) || bmp.compression != 0) return false;
    if (bmp.bits != 1 && bmp.bits != 4 && bmp.bits != 8 && bmp.bits != 16 && bmp.bits != 24 && bmp.bits != 32) return false;

    const size_t palette_stride = bmp.header_size == 12 ? 3 : 4;
    std::vector<uint8_t> palette;
    if (bmp.bits <= 8) {
        const auto palette_offset = static_cast<uint64_t>(14) + bmp.header_size;
        const size_t colors = bmp.palette_size ? bmp.palette_size : 1U << bmp.bits;
        if (colors > (1U << bmp.bits) || palette_offset + colors * palette_stride > bmp.pixels_offset) return false;
        palette.resize(colors * palette_stride);
        input.seekg(static_cast<std::streamoff>(palette_offset));
        input.read(reinterpret_cast<char*>(palette.data()), static_cast<std::streamsize>(palette.size()));
    }
    if (!input) return false;
    const uint64_t stride64 = ((static_cast<uint64_t>(bmp.width) * bmp.bits + 31) / 32) * 4;
    input.seekg(0, std::ios::end);
    const auto file_bytes = input.tellg();
    if (file_bytes <= 0 ||
        static_cast<uint64_t>(bmp.pixels_offset) + stride64 * static_cast<uint64_t>(bmp.height) >
            static_cast<uint64_t>(file_bytes)) {
        return false;
    }
    input.seekg(bmp.pixels_offset);

    out.w = bmp.width;
    out.h = bmp.height;
    out.rgb.resize(static_cast<size_t>(bmp.width) * bmp.height * 3);
    const size_t stride = static_cast<size_t>(stride64);
    std::vector<uint8_t> row(stride);
    for (int y = 0; y < bmp.height; ++y) {
        if (!input.read(reinterpret_cast<char*>(row.data()), static_cast<std::streamsize>(stride))) return false;
        const auto target_y = bmp.top_down ? y : bmp.height - 1 - y;
        auto* target = out.rgb.data() + static_cast<size_t>(target_y) * bmp.width * 3;
        for (int x = 0; x < bmp.width; ++x, target += 3) {
            const auto offset = static_cast<size_t>(x) * bmp.bits;
            if (bmp.bits <= 8) {
                const auto index = (row[offset / 8] >> (8 - bmp.bits - offset % 8)) & ((1U << bmp.bits) - 1);
                if (index >= palette.size() / palette_stride) return false;
                const auto* color = palette.data() + index * palette_stride;
                target[0] = color[2];
                target[1] = color[1];
                target[2] = color[0];
            } else if (bmp.bits == 16) {
                const auto color = read16(row.data() + offset / 8);
                target[0] = ((color >> 10) & 31) * 255 / 31;
                target[1] = ((color >> 5) & 31) * 255 / 31;
                target[2] = (color & 31) * 255 / 31;
            } else {
                const auto* color = row.data() + offset / 8;
                target[0] = color[2];
                target[1] = color[1];
                target[2] = color[0];
            }
        }
    }
    return true;
}

static int read_gif(GifFileType* gif, GifByteType* buffer, int length) {
    return static_cast<int>(std::fread(buffer, 1, length, static_cast<FILE*>(gif->UserData)));
}

static bool decode_gif_rgb(const std::string& path, RgbImage& out) {
    std::unique_ptr<FILE, FileCloser> file(open_image_file(path, "rb"));
    if (!file) return false;
    auto close = [](GifFileType* gif) { DGifCloseFile(gif, nullptr); };
    std::unique_ptr<GifFileType, decltype(close)> gif(DGifOpen(file.get(), read_gif, nullptr), close);
    if (!gif || !valid_canvas(gif->SWidth, gif->SHeight)) return false;

    int transparent = NO_TRANSPARENT_COLOR;
    GifRecordType record;
    while (DGifGetRecordType(gif.get(), &record) == GIF_OK) {
        if (record == TERMINATE_RECORD_TYPE) break;
        if (record == EXTENSION_RECORD_TYPE) {
            int code;
            GifByteType* block;
            if (DGifGetExtension(gif.get(), &code, &block) == GIF_ERROR) return false;
            if (code == GRAPHICS_EXT_FUNC_CODE && block && block[0] == 4 && (block[1] & 1)) transparent = block[4];
            while (block) {
                if (DGifGetExtensionNext(gif.get(), &block) == GIF_ERROR) return false;
            }
            continue;
        }
        if (record != IMAGE_DESC_RECORD_TYPE) continue;
        if (DGifGetImageDesc(gif.get()) == GIF_ERROR) return false;
        const auto& frame = gif->Image;
        const auto* palette = frame.ColorMap ? frame.ColorMap : gif->SColorMap;
        if (!palette || frame.Width <= 0 || frame.Height <= 0 || frame.Left < 0 || frame.Top < 0 ||
            frame.Left + frame.Width > gif->SWidth || frame.Top + frame.Height > gif->SHeight) return false;

        out.w = gif->SWidth;
        out.h = gif->SHeight;
        out.rgb.assign(static_cast<size_t>(out.w) * out.h * 3, 255);
        std::vector<GifPixelType> row(frame.Width);
        auto read_row = [&](int y) {
            if (DGifGetLine(gif.get(), row.data(), frame.Width) == GIF_ERROR) return false;
            auto* target = out.rgb.data() + (static_cast<size_t>(y + frame.Top) * out.w + frame.Left) * 3;
            for (int x = 0; x < frame.Width; ++x, target += 3) {
                const auto index = row[x];
                if (index == transparent) continue;
                if (index >= palette->ColorCount) return false;
                const auto& color = palette->Colors[index];
                target[0] = color.Red;
                target[1] = color.Green;
                target[2] = color.Blue;
            }
            return true;
        };
        if (frame.Interlace) {
            constexpr int starts[] = {0, 4, 2, 1}, steps[] = {8, 8, 4, 2};
            for (int pass = 0; pass < 4; ++pass) {
                for (int y = starts[pass]; y < frame.Height; y += steps[pass]) {
                    if (!read_row(y)) return false;
                }
            }
        } else {
            for (int y = 0; y < frame.Height; ++y) if (!read_row(y)) return false;
        }
        return true;
    }
    return false;
}

static RgbImage orient_rgb(const RgbImage& src) {
    const bool swap_axes = src.orientation >= 5;
    RgbImage dst;
    dst.w = swap_axes ? src.h : src.w;
    dst.h = swap_axes ? src.w : src.h;
    dst.rgb.resize(src.rgb.size());
    const bool reverse_x = src.orientation == 2 || src.orientation == 3 || src.orientation == 6 || src.orientation == 7;
    const bool reverse_y = src.orientation == 3 || src.orientation == 4 || src.orientation == 7 || src.orientation == 8;
    for (int y = 0; y < src.h; ++y) {
        for (int x = 0; x < src.w; ++x) {
            int dx = swap_axes ? y : x;
            int dy = swap_axes ? x : y;
            if (reverse_x) dx = dst.w - 1 - dx;
            if (reverse_y) dy = dst.h - 1 - dy;
            const auto from = (static_cast<size_t>(y) * src.w + x) * 3;
            const auto to = (static_cast<size_t>(dy) * dst.w + dx) * 3;
            std::memcpy(dst.rgb.data() + to, src.rgb.data() + from, 3);
        }
    }
    return dst;
}

static RgbImage resize_rgb_bilinear(const RgbImage& src, int dst_w, int dst_h) {
    RgbImage dst;
    dst.w = dst_w;
    dst.h = dst_h;
    dst.rgb.resize(static_cast<size_t>(dst_w) * dst_h * 3);
    const double sx = static_cast<double>(src.w) / dst_w;
    const double sy = static_cast<double>(src.h) / dst_h;
    for (int y = 0; y < dst_h; ++y) {
        double fy = (y + 0.5) * sy - 0.5;
        int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, src.h - 1);
        int y1 = std::min(y0 + 1, src.h - 1);
        double wy = std::clamp(fy - y0, 0.0, 1.0);
        for (int x = 0; x < dst_w; ++x) {
            double fx = (x + 0.5) * sx - 0.5;
            int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, src.w - 1);
            int x1 = std::min(x0 + 1, src.w - 1);
            double wx = std::clamp(fx - x0, 0.0, 1.0);
            const uint8_t* p00 = &src.rgb[(static_cast<size_t>(y0) * src.w + x0) * 3];
            const uint8_t* p10 = &src.rgb[(static_cast<size_t>(y0) * src.w + x1) * 3];
            const uint8_t* p01 = &src.rgb[(static_cast<size_t>(y1) * src.w + x0) * 3];
            const uint8_t* p11 = &src.rgb[(static_cast<size_t>(y1) * src.w + x1) * 3];
            uint8_t* out = &dst.rgb[(static_cast<size_t>(y) * dst_w + x) * 3];
            for (int c = 0; c < 3; ++c) {
                double top = p00[c] * (1.0 - wx) + p10[c] * wx;
                double bot = p01[c] * (1.0 - wx) + p11[c] * wx;
                out[c] = static_cast<uint8_t>(std::clamp(std::lround(top * (1.0 - wy) + bot * wy), 0L, 255L));
            }
        }
    }
    return dst;
}

// 预计算权重表的可分离区域平均下采样（水平 -> 垂直），兼顾插画防锯齿与 1 核 CPU 极速缩图
static RgbImage resize_rgb_area(const RgbImage& src, int dst_w, int dst_h) {
    struct Span {
        int start = 0;
        int count = 0;
        size_t offset = 0;
    };
    auto build_spans = [](int src_n, int dst_n, std::vector<Span>& spans, std::vector<float>& weights) {
        spans.resize(static_cast<size_t>(dst_n));
        weights.clear();
        weights.reserve(static_cast<size_t>(src_n + dst_n * 2));
        const double scale = static_cast<double>(src_n) / dst_n;
        for (int d = 0; d < dst_n; ++d) {
            double a = d * scale;
            double b = std::min(static_cast<double>(src_n), (d + 1) * scale);
            int i0 = static_cast<int>(std::floor(a));
            int i1 = std::min(src_n - 1, static_cast<int>(std::ceil(b)) - 1);
            if (i1 < i0) i1 = i0;
            Span sp{i0, i1 - i0 + 1, weights.size()};
            double wsum = 0.0;
            for (int i = i0; i <= i1; ++i) {
                double w = std::max(0.0, std::min(b, static_cast<double>(i + 1)) - std::max(a, static_cast<double>(i)));
                weights.push_back(static_cast<float>(w));
                wsum += w;
            }
            const float inv = wsum > 0.0 ? static_cast<float>(1.0 / wsum) : 1.0f;
            for (int k = 0; k < sp.count; ++k) weights[sp.offset + static_cast<size_t>(k)] *= inv;
            spans[static_cast<size_t>(d)] = sp;
        }
    };

    std::vector<Span> hspans, vspans;
    std::vector<float> hweights, vweights;
    build_spans(src.w, dst_w, hspans, hweights);
    build_spans(src.h, dst_h, vspans, vweights);

    // 按目标输出行窗口流式复用水平下采样条带缓存，消除亿级像素图整高 float 中间缓冲（约 384 MB）。
    auto horiz_row = [&](int y, std::vector<float>& out_row) {
        const uint8_t* srow = src.rgb.data() + static_cast<size_t>(y) * src.w * 3;
        out_row.resize(static_cast<size_t>(dst_w) * 3);
        for (int dx = 0; dx < dst_w; ++dx) {
            const Span& sp = hspans[static_cast<size_t>(dx)];
            const float* wptr = hweights.data() + sp.offset;
            const uint8_t* p = srow + static_cast<size_t>(sp.start) * 3;
            float r = 0.0f, g = 0.0f, b = 0.0f;
            for (int k = 0; k < sp.count; ++k, p += 3) {
                const float w = wptr[k];
                r += p[0] * w;
                g += p[1] * w;
                b += p[2] * w;
            }
            float* out = out_row.data() + static_cast<size_t>(dx) * 3;
            out[0] = r;
            out[1] = g;
            out[2] = b;
        }
    };

    RgbImage dst;
    dst.w = dst_w;
    dst.h = dst_h;
    dst.rgb.resize(static_cast<size_t>(dst_w) * dst_h * 3);
    std::vector<float> acc(static_cast<size_t>(dst_w) * 3);
    std::vector<float> hrow_buf;
    int cached_y = -1;
    for (int dy = 0; dy < dst_h; ++dy) {
        const Span& sp = vspans[static_cast<size_t>(dy)];
        const float* wptr = vweights.data() + sp.offset;
        std::fill(acc.begin(), acc.end(), 0.0f);
        for (int k = 0; k < sp.count; ++k) {
            const int sy = sp.start + k;
            if (sy != cached_y) {
                horiz_row(sy, hrow_buf);
                cached_y = sy;
            }
            const float w = wptr[k];
            for (size_t c = 0; c < acc.size(); ++c) acc[c] += hrow_buf[c] * w;
        }
        uint8_t* drow = dst.rgb.data() + static_cast<size_t>(dy) * dst_w * 3;
        for (size_t c = 0; c < acc.size(); ++c) {
            int v = static_cast<int>(acc[c] + 0.5f);
            drow[c] = static_cast<uint8_t>(std::clamp(v, 0, 255));
        }
    }
    return dst;
}

static RgbImage resize_rgb_smart(const RgbImage& src, int dst_w, int dst_h) {
    if (src.w > dst_w && src.h > dst_h &&
        (static_cast<double>(src.w) / dst_w >= 1.4 || static_cast<double>(src.h) / dst_h >= 1.4)) {
        return resize_rgb_area(src, dst_w, dst_h);
    }
    return resize_rgb_bilinear(src, dst_w, dst_h);
}

static bool write_jpeg_raw(jpeg_compress_struct& cinfo, FILE* fp, const uint8_t* rgb,
                           int w, int h, int quality, unsigned char** out_mem, unsigned long* out_size) {
    JpegErrMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_err_exit;
    volatile bool mem_dest_ready = false;
    if (setjmp(jerr.setjmp_buffer)) {
        // libjpeg 仅在终止输出目标时才回写扩容后的缓冲区指针。
        if (mem_dest_ready) cinfo.dest->term_destination(&cinfo);
        jpeg_destroy_compress(&cinfo);
        return false;
    }
    jpeg_create_compress(&cinfo);
    if (fp) {
        jpeg_stdio_dest(&cinfo, fp);
    } else {
        jpeg_mem_dest(&cinfo, out_mem, out_size);
        mem_dest_ready = true;
    }
    cinfo.image_width = static_cast<JDIMENSION>(w);
    cinfo.image_height = static_cast<JDIMENSION>(h);
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    cinfo.optimize_coding = TRUE;
    jpeg_set_quality(&cinfo, quality, TRUE);
    if (fp) jpeg_simple_progression(&cinfo);
    jpeg_start_compress(&cinfo, TRUE);
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = const_cast<uint8_t*>(rgb + static_cast<size_t>(cinfo.next_scanline) * w * 3);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    return true;
}

static bool write_jpeg_file_raw(FILE* fp, const uint8_t* rgb, int w, int h, int quality) {
    jpeg_compress_struct cinfo{};
    return write_jpeg_raw(cinfo, fp, rgb, w, h, quality, nullptr, nullptr);
}

static bool write_jpeg_mem_raw(const uint8_t* rgb, int w, int h, int quality,
                              unsigned char** out_mem, unsigned long* out_size) {
    jpeg_compress_struct cinfo{};
    return write_jpeg_raw(cinfo, nullptr, rgb, w, h, quality, out_mem, out_size);
}

static bool encode_jpeg_rgb(const RgbImage& img, const std::string& dst_path, int quality) {
    const auto p = path_from_utf8(dst_path);
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    const auto tmp = make_unique_tmp_path(p);
    FILE* fp = open_image_file(utf8_path(tmp), "wb");
    if (!fp) return false;
    const bool encoded = write_jpeg_file_raw(fp, img.rgb.data(), img.w, img.h, quality);
    const bool closed = std::fclose(fp) == 0;
    if (encoded && closed && sakura::util::replace_file_atomic(tmp, p, ec)) return true;
    sakura::util::remove_quiet(tmp);
    return false;
}

static bool encode_webp_rgb(const RgbImage& img, const std::string& dst_path, int quality, bool archival = false) {
    const auto p = path_from_utf8(dst_path);
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    const auto tmp = make_unique_tmp_path(p);

    WebPConfig cfg;
    if (!WebPConfigPreset(&cfg, WEBP_PRESET_PICTURE, static_cast<float>(std::clamp(quality, 40, 96)))) return false;
    cfg.autofilter = 1;
    if (archival) {
        // 原图存储级轻降质：单遍高速高画质，保留细腻色阶与原分辨率
        cfg.method = 2;
        cfg.pass = 1;
        cfg.sns_strength = 45;
        cfg.filter_strength = 25;
        cfg.filter_sharpness = 1;
        cfg.preprocessing = 1;
    } else {
        // 缩略图极速刷新级：单遍高速 WebP（较 2-pass 提速 5~6 倍，1 核冷生成毫秒级，体积仅 ~16KB）
        cfg.method = 1;
        cfg.pass = 1;
        cfg.sns_strength = 55;
        cfg.filter_strength = 35;
        cfg.filter_sharpness = 2;
        cfg.preprocessing = 1;
    }
    if (!WebPValidateConfig(&cfg)) return false;

    WebPPicture pic;
    if (!WebPPictureInit(&pic)) return false;
    pic.use_argb = 0;
    pic.width = img.w;
    pic.height = img.h;
    if (!WebPPictureImportRGB(&pic, img.rgb.data(), img.w * 3)) {
        WebPPictureFree(&pic);
        return false;
    }
    WebPMemoryWriter writer;
    WebPMemoryWriterInit(&writer);
    pic.writer = WebPMemoryWrite;
    pic.custom_ptr = &writer;

    bool encoded = WebPEncode(&cfg, &pic) != 0;
    WebPPictureFree(&pic);
    if (!encoded || !writer.mem || writer.size == 0) {
        WebPMemoryWriterClear(&writer);
        return false;
    }

    FILE* fp = open_image_file(utf8_path(tmp), "wb");
    if (!fp) {
        WebPMemoryWriterClear(&writer);
        return false;
    }
    const bool written = std::fwrite(writer.mem, 1, writer.size, fp) == writer.size;
    const bool closed = std::fclose(fp) == 0;
    WebPMemoryWriterClear(&writer);
    if (written && closed && sakura::util::replace_file_atomic(tmp, p, ec)) return true;
    sakura::util::remove_quiet(tmp);
    return false;
}

bool encode_jpeg_rgb_memory(const uint8_t* rgb, int width, int height, int quality, std::vector<uint8_t>& out) {
    if (!rgb || width <= 0 || height <= 0) return false;
    unsigned char* mem = nullptr;
    unsigned long mem_size = 0;
    const bool encoded = write_jpeg_mem_raw(rgb, width, height, std::clamp(quality, 40, 95), &mem, &mem_size);
    std::unique_ptr<unsigned char, decltype(&std::free)> buffer(mem, std::free);
    if (!encoded || !mem || mem_size == 0) return false;
    out.assign(mem, mem + mem_size);
    return true;
}

static bool decode_image_rgb(const std::string& src_path, int target_w, RgbImage& img) {
    std::ifstream input(path_from_utf8(src_path), std::ios::binary);
    uint8_t sig[12];
    if (!input.read(reinterpret_cast<char*>(sig), sizeof(sig))) return false;
    input.close();

    bool ok = false;
    if (sig[0] == 0xff && sig[1] == 0xd8) ok = decode_jpeg_rgb(src_path, img, target_w);
    else if (png_sig_cmp(sig, 0, 8) == 0) ok = decode_png_rgb(src_path, img);
    else if (std::memcmp(sig, "GIF8", 4) == 0) ok = decode_gif_rgb(src_path, img);
    else if (sig[0] == 'B' && sig[1] == 'M') ok = decode_bmp_rgb(src_path, img);
    else if (std::memcmp(sig, "RIFF", 4) == 0 && std::memcmp(sig + 8, "WEBP", 4) == 0)
        ok = decode_webp_rgb(src_path, img, target_w);
    return ok && img.w > 0 && img.h > 0;
}

bool compute_dhash64(const std::string& src_path, uint64_t& out_hash) {
    RgbImage img;
    if (!decode_image_rgb(src_path, 64, img)) return false;
    if (img.orientation != 1) img = orient_rgb(img);
    img = resize_rgb_smart(img, 9, 8);

    const auto luma = [](const uint8_t* pixel) {
        return 299 * pixel[0] + 587 * pixel[1] + 114 * pixel[2];
    };
    out_hash = 0;
    for (int y = 0; y < 8; ++y) {
        const auto* row = img.rgb.data() + y * img.w * 3;
        for (int x = 0; x < 8; ++x) {
            const auto* pixel = row + x * 3;
            if (luma(pixel) > luma(pixel + 3)) {
                out_hash |= uint64_t{1} << (y * 8 + x);
            }
        }
    }
    return true;
}

int hamming_distance64(uint64_t a, uint64_t b) {
    return static_cast<int>(std::popcount(a ^ b));
}

static bool prepare_thumbnail_rgb(const std::string& src_path, int max_width, bool blur, RgbImage& img) {
    if (!decode_image_rgb(src_path, max_width, img)) return false;
    if (img.orientation != 1) img = orient_rgb(img);
    if (max_width > 0 && img.w > max_width) {
        int dst_w = max_width;
        int dst_h = std::max(1, static_cast<int>(std::lround(static_cast<double>(img.h) * dst_w / img.w)));
        img = resize_rgb_smart(img, dst_w, dst_h);
    }
    if (blur) {
        // 在服务端缩至极小的色块再插值，受限预览不返回原图像素。
        const double scale = 8.0 / std::max(img.w, img.h);
        auto colors = resize_rgb_smart(img, std::max(1, int(img.w * scale)), std::max(1, int(img.h * scale)));
        img = resize_rgb_bilinear(colors, img.w, img.h);
    }
    return true;
}

bool generate_thumbnail_jpeg(const std::string& src_path,
                             const std::string& dst_path,
                             int max_width,
                             int quality, bool blur) {
    RgbImage img;
    if (!prepare_thumbnail_rgb(src_path, max_width, blur, img)) return false;
    return encode_jpeg_rgb(img, dst_path, quality);
}

bool generate_thumbnail_webp(const std::string& src_path,
                             const std::string& dst_path,
                             int max_width,
                             int quality, bool blur) {
    RgbImage img;
    if (!prepare_thumbnail_rgb(src_path, max_width, blur, img)) return false;
    return encode_webp_rgb(img, dst_path, quality, false);
}

bool prewarm_webp_pair(const std::string& src_path,
                       const std::string& dst_320,
                       const std::string& dst_240) {
    RgbImage img320;
    if (!prepare_thumbnail_rgb(src_path, 320, false, img320)) return false;
    std::error_code ec;
    bool ok = true;
    if (!fs::exists(path_from_utf8(dst_320), ec) || fs::file_size(path_from_utf8(dst_320), ec) == 0) {
        ok = encode_webp_rgb(img320, dst_320, 70, false) && ok;
    }
    if (!fs::exists(path_from_utf8(dst_240), ec) || fs::file_size(path_from_utf8(dst_240), ec) == 0) {
        if (img320.w > 240) {
            const int dst_h = std::max(1, static_cast<int>(std::lround(static_cast<double>(img320.h) * 240 / img320.w)));
            const auto img240 = resize_rgb_smart(img320, 240, dst_h);
            ok = encode_webp_rgb(img240, dst_240, 68, false) && ok;
        } else {
            ok = encode_webp_rgb(img320, dst_240, 68, false) && ok;
        }
    }
    return ok;
}

StorageOptimizeResult optimize_storage_image(const std::string& src_path,
                                             int quality,
                                             bool convert_to_webp,
                                             int min_saving_pct,
                                             bool dry_run,
                                             const std::string& dst_dir) {
    StorageOptimizeResult res;
    res.final_path = src_path;
    std::error_code ec;
    const auto src_p = path_from_utf8(src_path);
    const auto orig_size = fs::file_size(src_p, ec);
    if (ec || orig_size < 32768) return res;
    res.before_bytes = static_cast<int64_t>(orig_size);
    res.after_bytes = res.before_bytes;

    const auto ext = lower_ext(src_path);
    // 跳过 GIF，避免动图降级为静态单帧
    if (ext == ".gif") return res;
    if (ext != ".jpg" && ext != ".jpeg" && ext != ".jfif" && ext != ".png" && ext != ".webp" && ext != ".bmp") {
        return res;
    }

    RgbImage img;
    std::ifstream input(src_p, std::ios::binary);
    uint8_t sig[12]{};
    if (!input.read(reinterpret_cast<char*>(sig), sizeof(sig))) return res;
    input.close();

    bool ok = false;
    if (sig[0] == 0xff && sig[1] == 0xd8) ok = decode_jpeg_rgb(src_path, img, 0);
    else if (png_sig_cmp(sig, 0, 8) == 0) ok = decode_png_rgb(src_path, img);
    else if (sig[0] == 'B' && sig[1] == 'M') ok = decode_bmp_rgb(src_path, img);
    else if (std::memcmp(sig, "RIFF", 4) == 0 && std::memcmp(sig + 8, "WEBP", 4) == 0)
        ok = decode_webp_rgb(src_path, img, 0);
    if (!ok || img.w <= 0 || img.h <= 0) return res;

    res.supported = true;
    if (img.orientation != 1) img = orient_rgb(img);

    const bool out_webp = convert_to_webp || ext == ".webp" || ext == ".png" || ext == ".bmp";
    const int q = std::clamp(quality, 75, 95);
    const bool staged_out = !dst_dir.empty();
    fs::path target_p = staged_out ? (path_from_utf8(dst_dir) / src_p.filename()) : src_p;
    if (out_webp && ext != ".webp") {
        target_p.replace_extension(".webp");
        if (!dry_run && fs::exists(target_p, ec) && target_p != src_p) return res;
    }
    if (staged_out && !dry_run) fs::create_directories(target_p.parent_path(), ec);
    fs::path probe_p;
    if (dry_run) {
        static std::atomic<uint64_t> dry_seq{0};
        std::error_code tmp_ec;
        auto tmp_dir = fs::temp_directory_path(tmp_ec);
        if (!tmp_ec) {
            probe_p = tmp_dir / ("sakura-opt-dry-" + std::to_string(dry_seq.fetch_add(1, std::memory_order_relaxed)) +
                                 (out_webp ? ".webp" : ".jpg"));
        }
    }
    if (probe_p.empty()) probe_p = make_unique_tmp_path(target_p);
    const auto probe_path = utf8_path(probe_p);
    const bool encoded = out_webp
        ? encode_webp_rgb(img, probe_path, q, true)
        : encode_jpeg_rgb(img, probe_path, q);
    if (!encoded) {
        sakura::util::remove_quiet(probe_p);
        return res;
    }

    const auto cand_size = fs::file_size(probe_p, ec);
    if (ec || cand_size == 0) {
        sakura::util::remove_quiet(probe_p);
        return res;
    }

    const int64_t max_accept = (res.before_bytes * (100 - std::clamp(min_saving_pct, 1, 80))) / 100;
    if (static_cast<int64_t>(cand_size) > max_accept) {
        sakura::util::remove_quiet(probe_p);
        return res;
    }

    res.would_save = true;
    res.after_bytes = static_cast<int64_t>(cand_size);
    if (dry_run) {
        sakura::util::remove_quiet(probe_p);
        res.final_path = utf8_path(target_p);
        return res;
    }

    // 原子 rename 始终替换为新 inode，绝不原地覆写既有硬链接
    if (!sakura::util::replace_file_atomic(probe_p, target_p, ec)) {
        sakura::util::remove_quiet(probe_p);
        res.after_bytes = res.before_bytes;
        res.would_save = false;
        return res;
    }
    if (!staged_out && target_p != src_p) sakura::util::remove_quiet(src_p);
    res.applied = true;
    res.final_path = utf8_path(target_p);
    return res;
}

std::vector<uint8_t> strip_image_metadata_bytes(const std::vector<uint8_t>& in, std::string_view mime,
                                                int preserve_jpeg_orientation) {
    if (in.empty()) return in;
    if (mime == "image/jpeg" && in.size() >= 4 && in[0] == 0xFF && in[1] == 0xD8) {
        std::vector<uint8_t> out;
        out.reserve(in.size() + 36);
        out.push_back(0xFF);
        out.push_back(0xD8);
        if (preserve_jpeg_orientation >= 2 && preserve_jpeg_orientation <= 8) {
            const uint8_t orient_app1[36] = {
                0xFF, 0xE1, 0x00, 0x22, 'E', 'x', 'i', 'f', 0x00, 0x00,
                'I', 'I', 0x2A, 0x00, 0x08, 0x00, 0x00, 0x00,
                0x01, 0x00, 0x12, 0x01, 0x03, 0x00, 0x01, 0x00, 0x00, 0x00,
                static_cast<uint8_t>(preserve_jpeg_orientation), 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00,
            };
            out.insert(out.end(), orient_app1, orient_app1 + sizeof(orient_app1));
        }
        size_t pos = 2;
        while (pos < in.size()) {
            if (in[pos] != 0xFF) return in;
            size_t marker_start = pos;
            while (pos < in.size() && in[pos] == 0xFF) ++pos;
            if (pos >= in.size()) return in;
            const uint8_t marker = in[pos++];
            // EOI：立即结束并丢弃后续隐藏尾数据
            if (marker == 0xD9) {
                out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(marker_start),
                           in.begin() + static_cast<std::ptrdiff_t>(pos));
                return out;
            }
            // SOS：按结构化段解析（跳过 SOS 头与后续渐进扫描间的 DHT/DQT/DRI/APPn），仅在真实 EOI 处截断
            if (marker == 0xDA) {
                if (pos + 2 > in.size()) return in;
                const size_t sos_len = (static_cast<size_t>(in[pos]) << 8) | in[pos + 1];
                if (sos_len < 2 || pos + sos_len > in.size()) return in;
                out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(marker_start),
                           in.begin() + static_cast<std::ptrdiff_t>(pos + sos_len));
                pos += sos_len;
                bool in_scan = true;
                while (pos < in.size()) {
                    if (in_scan) {
                        if (in[pos] != 0xFF) {
                            out.push_back(in[pos++]);
                            continue;
                        }
                        if (pos + 1 >= in.size()) return in;
                        if (in[pos + 1] == 0x00) {
                            out.push_back(0xFF);
                            out.push_back(0x00);
                            pos += 2;
                            continue;
                        }
                        const size_t m_start = pos;
                        while (pos < in.size() && in[pos] == 0xFF) ++pos;
                        if (pos >= in.size()) return in;
                        const uint8_t m = in[pos++];
                        if (m >= 0xD0 && m <= 0xD7) {
                            out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(m_start),
                                       in.begin() + static_cast<std::ptrdiff_t>(pos));
                            continue;
                        }
                        if (m == 0xD9) {
                            out.push_back(0xFF);
                            out.push_back(0xD9);
                            return out;
                        }
                        if (m == 0x01) {
                            out.push_back(0xFF);
                            out.push_back(0x01);
                            continue;
                        }
                        if (pos + 2 > in.size()) return in;
                        const size_t slen = (static_cast<size_t>(in[pos]) << 8) | in[pos + 1];
                        if (slen < 2 || pos + slen > in.size()) return in;
                        if (m != 0xE1 && m != 0xED && m != 0xFE) {
                            out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(m_start),
                                       in.begin() + static_cast<std::ptrdiff_t>(pos + slen));
                        }
                        pos += slen;
                        in_scan = (m == 0xDA);
                    } else {
                        if (in[pos] != 0xFF) return in;
                        const size_t m_start = pos;
                        while (pos < in.size() && in[pos] == 0xFF) ++pos;
                        if (pos >= in.size()) return in;
                        const uint8_t m = in[pos++];
                        if (m == 0xD9) {
                            out.push_back(0xFF);
                            out.push_back(0xD9);
                            return out;
                        }
                        if (m == 0x00 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) {
                            out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(m_start),
                                       in.begin() + static_cast<std::ptrdiff_t>(pos));
                            continue;
                        }
                        if (pos + 2 > in.size()) return in;
                        const size_t slen = (static_cast<size_t>(in[pos]) << 8) | in[pos + 1];
                        if (slen < 2 || pos + slen > in.size()) return in;
                        if (m != 0xE1 && m != 0xED && m != 0xFE) {
                            out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(m_start),
                                       in.begin() + static_cast<std::ptrdiff_t>(pos + slen));
                        }
                        pos += slen;
                        if (m == 0xDA) in_scan = true;
                    }
                }
                return out;
            }
            if (marker == 0x00 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
                out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(marker_start),
                           in.begin() + static_cast<std::ptrdiff_t>(pos));
                continue;
            }
            if (pos + 2 > in.size()) return in;
            const size_t seg_len = (static_cast<size_t>(in[pos]) << 8) | in[pos + 1];
            if (seg_len < 2 || pos + seg_len > in.size()) return in;
            // 仅丢弃 APP1 (EXIF/XMP)、APP13 (IPTC) 与 COM 注释，保留 APP0/APP2 ICC 及全部像素表
            if (marker != 0xE1 && marker != 0xED && marker != 0xFE) {
                out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(marker_start),
                           in.begin() + static_cast<std::ptrdiff_t>(pos + seg_len));
            }
            pos += seg_len;
        }
        return out;
    }
    if (mime == "image/png" && in.size() >= 8 &&
        std::memcmp(in.data(), "\x89PNG\r\n\x1a\n", 8) == 0) {
        std::vector<uint8_t> out;
        out.reserve(in.size());
        out.insert(out.end(), in.begin(), in.begin() + 8);
        size_t pos = 8;
        while (pos + 12 <= in.size()) {
            const size_t len = (static_cast<size_t>(in[pos]) << 24) |
                               (static_cast<size_t>(in[pos + 1]) << 16) |
                               (static_cast<size_t>(in[pos + 2]) << 8) |
                               static_cast<size_t>(in[pos + 3]);
            if (len > in.size() - pos - 12) return in;
            const char* type = reinterpret_cast<const char*>(in.data() + pos + 4);
            const bool drop = (std::memcmp(type, "tEXt", 4) == 0 ||
                               std::memcmp(type, "iTXt", 4) == 0 ||
                               std::memcmp(type, "zTXt", 4) == 0 ||
                               std::memcmp(type, "eXIf", 4) == 0);
            const size_t chunk_total = 12 + len;
            if (!drop) {
                out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(pos),
                           in.begin() + static_cast<std::ptrdiff_t>(pos + chunk_total));
            }
            pos += chunk_total;
            if (std::memcmp(type, "IEND", 4) == 0) return out;
        }
        return in;
    }
    if (mime == "image/webp" && in.size() >= 12 &&
        std::memcmp(in.data(), "RIFF", 4) == 0 && std::memcmp(in.data() + 8, "WEBP", 4) == 0) {
        const uint32_t declared_riff = static_cast<uint32_t>(in[4]) |
                                       (static_cast<uint32_t>(in[5]) << 8) |
                                       (static_cast<uint32_t>(in[6]) << 16) |
                                       (static_cast<uint32_t>(in[7]) << 24);
        if (declared_riff < 4) return in;
        const size_t parse_end = std::min(in.size(), 8 + static_cast<size_t>(declared_riff));
        std::vector<uint8_t> out;
        out.reserve(parse_end);
        out.insert(out.end(), in.begin(), in.begin() + 12);
        size_t pos = 12;
        bool stripped = (in.size() > parse_end);
        while (pos + 8 <= parse_end) {
            const uint32_t chunk_len = static_cast<uint32_t>(in[pos + 4]) |
                                       (static_cast<uint32_t>(in[pos + 5]) << 8) |
                                       (static_cast<uint32_t>(in[pos + 6]) << 16) |
                                       (static_cast<uint32_t>(in[pos + 7]) << 24);
            const size_t pad = (chunk_len & 1u) ? 1u : 0u;
            if (static_cast<size_t>(chunk_len) > parse_end - pos - 8 ||
                pad > parse_end - pos - 8 - chunk_len) {
                return in;
            }
            const char* fourcc = reinterpret_cast<const char*>(in.data() + pos);
            const size_t total = 8 + static_cast<size_t>(chunk_len) + pad;
            if (std::memcmp(fourcc, "EXIF", 4) == 0 || std::memcmp(fourcc, "XMP ", 4) == 0) {
                stripped = true;
            } else {
                const size_t start_off = out.size();
                out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(pos),
                           in.begin() + static_cast<std::ptrdiff_t>(pos + total));
                if (std::memcmp(fourcc, "VP8X", 4) == 0 && chunk_len >= 10) {
                    out[start_off + 8] &= static_cast<uint8_t>(~(0x04u | 0x08u));
                }
            }
            pos += total;
        }
        if (!stripped) return in;
        const uint32_t riff_size = static_cast<uint32_t>(out.size() - 8);
        out[4] = static_cast<uint8_t>(riff_size & 0xFFu);
        out[5] = static_cast<uint8_t>((riff_size >> 8) & 0xFFu);
        out[6] = static_cast<uint8_t>((riff_size >> 16) & 0xFFu);
        out[7] = static_cast<uint8_t>((riff_size >> 24) & 0xFFu);
        return out;
    }
    return in;
}

} // namespace sakura::img
