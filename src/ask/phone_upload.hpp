// maxask: the pure parts of the phone remote's photo upload (docs/PHONE_PLAN.md "Photo upload"): file name sanitising, numbered
// names, image type sniffing from the first bytes, the default folder.  No sockets, no disk writes (except none).
#pragma once
#include <filesystem>
#include <string>
#include <string_view>

namespace max::ask {

enum class ImageType { None, Jpeg, Png, Heic, Avif, Gif, Webp, Tiff, Bmp };

/// The type named by the first bytes (at least min(file size, kSniffBytes) of them), ImageType::None when not a photo.
inline constexpr size_t kSniffBytes = 16;
ImageType sniff_image(std::string_view head);
/// Canonical lower-case extension without the dot ("jpg", "png", "heic", "avif", "gif", "webp", "tif", "bmp"); "" for None.
const char* image_extension(ImageType t);

/// %XX decoding of a query value ('+' stays '+'); a malformed escape is kept as written.
std::string url_decode(std::string_view s);

/// A safe file name for the saved photo: base name only, no separators, "..", control or <>:"/\|?*, no reserved device names, at
/// most 120 characters, the extension replaced by the detected type's when missing or not one of its usual ones.  An empty result
/// becomes "photo-<utc_stamp>".  `raw` is the (already URL-decoded) name the phone sent, UTF-8.
std::string safe_upload_name(std::string_view raw, ImageType type, std::string_view utc_stamp);

/// "a.jpg", 1 -> "a.jpg"; "a.jpg", 2 -> "a (2).jpg".
std::string numbered_name(std::string_view name, int n);

/// SHGetKnownFolderPath(FOLDERID_Pictures)\Max uploads (empty when Windows cannot say).  Not created here.
std::filesystem::path default_uploads_dir();

}  // namespace max::ask
