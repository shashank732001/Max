// The pure parts of the phone photo upload: type sniffing, name sanitising, numbered names, URL decoding.
#include <doctest/doctest.h>

#include <string>

#include "ask/phone_upload.hpp"

using namespace max::ask;

namespace {
std::string pad(std::string head) { return head + std::string(16, '\x01'); }
const std::string S = "20260101-000000";
}  // namespace

TEST_CASE("phone upload: image types are told from the first bytes") {
  CHECK(sniff_image(pad("\xFF\xD8\xFF\xE0")) == ImageType::Jpeg);
  CHECK(sniff_image(pad("\x89PNG\r\n\x1A\n")) == ImageType::Png);
  for (const char* brand : {"heic", "heix", "hevc", "heim", "heis", "mif1", "msf1"})
    CHECK_MESSAGE(sniff_image(pad(std::string("\0\0\0\x18" "ftyp", 8) + brand)) == ImageType::Heic, brand);
  CHECK(sniff_image(pad(std::string("\0\0\0\x1C" "ftypavif", 12))) == ImageType::Avif);
  CHECK(sniff_image(pad(std::string("\0\0\0\x1C" "ftypmp42", 12))) == ImageType::None);  // a video
  CHECK(sniff_image(pad("GIF89a")) == ImageType::Gif);
  CHECK(sniff_image(pad("GIF87a")) == ImageType::Gif);
  CHECK(sniff_image(pad(std::string("RIFF\x10\0\0\0WEBP", 12))) == ImageType::Webp);
  CHECK(sniff_image(pad(std::string("RIFF\x10\0\0\0WAVE", 12))) == ImageType::None);
  CHECK(sniff_image(pad(std::string("II*\0", 4))) == ImageType::Tiff);
  CHECK(sniff_image(pad(std::string("MM\0*", 4))) == ImageType::Tiff);
  CHECK(sniff_image(pad(std::string("BM\x36\x00\x0C\x00\x00\x00\x00\x00", 10))) == ImageType::Bmp);
  CHECK(sniff_image(pad("MZ\x90")) == ImageType::None);
  CHECK(sniff_image(pad("<!DOCTYPE html>")) == ImageType::None);
  CHECK(sniff_image(pad("BM is not a bitmap")) == ImageType::None);
  CHECK(sniff_image("") == ImageType::None);
  CHECK(sniff_image("\xFF\xD8") == ImageType::None);
}

TEST_CASE("phone upload: names are reduced to a safe base name") {
  const auto J = ImageType::Jpeg;
  CHECK(safe_upload_name("IMG_0001.JPG", J, S) == "IMG_0001.jpg");
  CHECK(safe_upload_name("../../x.jpg", J, S) == "x.jpg");
  CHECK(safe_upload_name("C:\\Users\\me\\x.jpg", J, S) == "x.jpg");
  CHECK(safe_upload_name("C:x.jpg", J, S) == "C_x.jpg");
  CHECK(safe_upload_name("CON.jpg", J, S) == "_CON.jpg");
  CHECK(safe_upload_name("nul", J, S) == "_nul.jpg");
  CHECK(safe_upload_name("com1.txt", J, S) == "_com1.jpg");
  CHECK(safe_upload_name("a<b>c\"d|e?f*g.jpg", J, S) == "a_b_c_d_e_f_g.jpg");
  CHECK(safe_upload_name("a\x01\x1F" "b\x7F.jpg", J, S) == "a__b_.jpg");
  CHECK(safe_upload_name("a..b.jpg", J, S).find("..") == std::string::npos);
  CHECK(safe_upload_name("x.jpg. . ", J, S) == "x.jpg");
  CHECK(safe_upload_name("evil.exe", J, S) == "evil.jpg");           // wrong extension -> the detected type's
  CHECK(safe_upload_name("noext", ImageType::Png, S) == "noext.png");  // missing extension
  CHECK(safe_upload_name("a.jpeg", J, S) == "a.jpeg");               // a usual extension of the type stays
  CHECK(safe_upload_name("a.HEIF", ImageType::Heic, S) == "a.heif");
  CHECK(safe_upload_name("a.dng", ImageType::Tiff, S) == "a.dng");
  CHECK(safe_upload_name("", J, S) == "photo-20260101-000000.jpg");
  CHECK(safe_upload_name("..", J, S) == "photo-20260101-000000.jpg");
  CHECK(safe_upload_name("/", J, S) == "photo-20260101-000000.jpg");
  CHECK(safe_upload_name(".jpg", J, S) == "photo-20260101-000000.jpg");
  CHECK(safe_upload_name("caf\xC3\xA9.jpg", J, S) == "caf\xC3\xA9.jpg");  // UTF-8 stays
  CHECK(safe_upload_name("bad\xFF.jpg", J, S) == "bad_.jpg");           // invalid UTF-8 does not
  const std::string longn = safe_upload_name(std::string(500, 'a') + ".jpg", J, S);
  CHECK(longn.size() == 120);
  CHECK(longn.substr(longn.size() - 4) == ".jpg");
}

TEST_CASE("phone upload: numbered names and URL decoding") {
  CHECK(numbered_name("a.jpg", 1) == "a.jpg");
  CHECK(numbered_name("a.jpg", 2) == "a (2).jpg");
  CHECK(numbered_name("a.b.jpg", 10) == "a.b (10).jpg");
  CHECK(numbered_name("noext", 3) == "noext (3)");
  CHECK(url_decode("a%20b%2Fc") == "a b/c");
  CHECK(url_decode("a+b") == "a+b");
  CHECK(url_decode("100%") == "100%");
  CHECK(url_decode("%zz%4") == "%zz%4");
  CHECK(url_decode("%E2%9C%93") == "\xE2\x9C\x93");
}

TEST_CASE("phone upload: the default folder is <Pictures>\\Max uploads") {
  const auto p = default_uploads_dir();
  REQUIRE(!p.empty());
  CHECK(p.filename() == L"Max uploads");
}
