// maxask: the pure parts of the phone remote's upload (docs/PHONE_PLAN.md "Photo upload"): file name sanitising, numbered
// names, photo and document type checks from the first bytes plus the extension, Mark-of-the-Web, the default folder.  No
// sockets; the only disk write is the Zone.Identifier stream in mark_of_the_web().
#pragma once
#include <cstdint>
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

/// What an accepted upload is.  A photo is saved with its extension normalised to the detected type; a document keeps its own
/// extension and is marked with Mark-of-the-Web.
enum class UploadKind { Refused, Photo, Document };
struct UploadType {
  UploadKind kind = UploadKind::Refused;
  ImageType image = ImageType::None;  // Photo only
};
/// Plain text is checked over this many leading bytes (no NUL, valid UTF-8); everything else needs kSniffBytes.
inline constexpr size_t kTextCheckBytes = 64 * 1024;
/// How many leading bytes classify_upload() needs for this (raw, URL-decoded) name.
size_t check_bytes(std::string_view raw_name);
/// Decides an upload from its name, its first bytes (at least check_bytes(name) of them, or the whole file) and its total size.
/// Blocked names (executables, scripts, web and markup types) are refused whatever the bytes say.
UploadType classify_upload(std::string_view raw_name, std::string_view head, uint64_t total);

/// %XX decoding of a query value ('+' stays '+'); a malformed escape is kept as written.
std::string url_decode(std::string_view s);

/// A safe file name for the saved photo: base name only, no separators, "..", control or <>:"/\|?*, no reserved device names, at
/// most 120 characters, the extension replaced by the detected type's when missing or not one of its usual ones.  An empty result
/// becomes "photo-<utc_stamp>".  `raw` is the (already URL-decoded) name the phone sent, UTF-8.
std::string safe_upload_name(std::string_view raw, ImageType type, std::string_view utc_stamp);
/// The same for a document: the name's own extension is kept (classify_upload() already checked it).
std::string safe_document_name(std::string_view raw, std::string_view utc_stamp);

/// "a.jpg", 1 -> "a.jpg"; "a.jpg", 2 -> "a (2).jpg".
std::string numbered_name(std::string_view name, int n);

/// Writes the Zone.Identifier stream (ZoneId=3: the Internet zone, so Office and Windows open the file in Protected View).  False
/// when the stream cannot be written (a file system without streams); the file itself is left alone.
bool mark_of_the_web(const std::filesystem::path& file);

/// SHGetKnownFolderPath(FOLDERID_Pictures)\Max uploads (empty when Windows cannot say).  Not created here.
std::filesystem::path default_uploads_dir();

}  // namespace max::ask
