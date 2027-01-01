#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sakura::img {

struct ImageInfo {
    int width = 0;
    int height = 0;
    int orientation = 1;
    bool valid = false;
};

// 仅解析文件头快速获取宽高，避免全量解码
ImageInfo probe_image(const std::string& path);

bool compute_dhash64(const std::string& src_path, uint64_t& out_hash);
int hamming_distance64(uint64_t a, uint64_t b);

// 生成高质量优化渐进式 JPEG 缩略图（支持 JPEG / PNG / WebP / GIF / BMP 输入，自动保持宽高比与原子落盘）
bool generate_thumbnail_jpeg(const std::string& src_path,
                             const std::string& dst_path,
                             int max_width,
                             int quality = 80, bool blur = false);

// 生成高压缩率 WebP 缩略图（针对插画线稿调优，体积较 JPEG 减小约 35%-55%，原子落盘）
bool generate_thumbnail_webp(const std::string& src_path,
                             const std::string& dst_path,
                             int max_width,
                             int quality = 78, bool blur = false);

// 单次解码批量预热多档 WebP 缩略图（如 320 + 240），避免重复解码原图，极速预热全库缓存
bool prewarm_webp_pair(const std::string& src_path,
                       const std::string& dst_320,
                       const std::string& dst_240);

// 将内存中的 RGB 图像编码为优化 JPEG 字节流（用于服务端动态验证码栅格图生成）
bool encode_jpeg_rgb_memory(const uint8_t* rgb, int width, int height, int quality, std::vector<uint8_t>& out);

// 存储层无损分辨率轻降质压缩结果（原图宽高保持 100% 不变，仅优化编码与轻微质量以节省磁盘空间）
struct StorageOptimizeResult {
    bool supported = false;
    bool applied = false;
    bool would_save = false;
    int64_t before_bytes = 0;
    int64_t after_bytes = 0;
    std::string final_path;
};

// 对单张图库原图执行保分辨率存储压缩（支持 dry_run 预演与独立输出目录 dst_dir，绝不原地覆写硬链接）
StorageOptimizeResult optimize_storage_image(const std::string& src_path,
                                             int quality = 88,
                                             bool convert_to_webp = true,
                                             int min_saving_pct = 15,
                                             bool dry_run = true,
                                             const std::string& dst_dir = "");

// 判断扩展名是否为支持的图片格式
bool is_supported_image_ext(const std::string& path);
std::string mime_for_ext(const std::string& path);

// 对外下发时无损剥离敏感元数据（JPEG APP1/APP13/COM，PNG tEXt/iTXt/zTXt/eXIf）；绝不改动磁盘原图。
// preserve_jpeg_orientation 为 2..8 时保留仅含 0x0112 的极简 36 字节 EXIF 段以免旋转图颠倒。
std::vector<uint8_t> strip_image_metadata_bytes(const std::vector<uint8_t>& in, std::string_view mime,
                                                int preserve_jpeg_orientation = 1);

} // namespace sakura::img
