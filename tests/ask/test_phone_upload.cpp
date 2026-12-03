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

namespace {
// The kind classify_upload() gives a whole small file with this name and these bytes.
UploadKind kind_of(const std::string& name, const std::string& bytes) { return classify_upload(name, bytes, bytes.size()).kind; }
}  // namespace

TEST_CASE("phone upload: documents are accepted when the bytes and the extension agree") {
  CHECK(kind_of("report.pdf", "%PDF-1.7\n" + std::string(100, 'x')) == UploadKind::Document);
  CHECK(kind_of("a.docx", std::string("PK\x03\x04", 4) + std::string(100, 'x')) == UploadKind::Document);
  for (const char* e : {"xlsx", "pptx", "pages", "numbers", "key", "odt", "ods", "odp", "epub"})
    CHECK_MESSAGE(kind_of(std::string("a.") + e, std::string("PK\x03\x04", 4) + "x") == UploadKind::Document, e);
  CHECK(kind_of("old.xls", std::string("\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8) + "x") == UploadKind::Document);
  CHECK(kind_of("old.doc", std::string("\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8) + "x") == UploadKind::Document);
  CHECK(kind_of("old.ppt", std::string("\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8) + "x") == UploadKind::Document);
  CHECK(kind_of("letter.rtf", "{\\rtf1\\ansi hello}") == UploadKind::Document);
  CHECK(kind_of("notes.txt", "hello\n") == UploadKind::Document);
  CHECK(kind_of("data.csv", "a,b\n1,\xC3\xA9\n") == UploadKind::Document);
  CHECK(kind_of("notes.md", "\xEF\xBB\xBF# BOM is fine\n") == UploadKind::Document);
  CHECK(kind_of("x.json", "{}") == UploadKind::Document);
  CHECK(kind_of("x.log", "line\n") == UploadKind::Document);
  CHECK(kind_of("IMG_1.JPG", pad("\xFF\xD8\xFF\xE0")) == UploadKind::Photo);
  CHECK(classify_upload("a.jpg", pad("\xFF\xD8\xFF\xE0"), 32).image == ImageType::Jpeg);
}

TEST_CASE("phone upload: documents are refused on a wrong or missing extension, a wrong magic, or a bad text file") {
  CHECK(kind_of("a.zip", "PK\x03\x04x") == UploadKind::Refused);
  CHECK(kind_of("a.jar", "PK\x03\x04x") == UploadKind::Refused);
  CHECK(kind_of("a.msi", std::string("\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8) + "x") == UploadKind::Refused);
  CHECK(kind_of("report.pdf", "MZ\x90" + std::string(100, '\0')) == UploadKind::Refused);
  CHECK(kind_of("a.docx", "%PDF-1.4 not a zip") == UploadKind::Refused);
  CHECK(kind_of("a.pdf", "PK\x03\x04x") == UploadKind::Refused);
  CHECK(kind_of("noext", "%PDF-1.4") == UploadKind::Refused);
  CHECK(kind_of("a.html", "<html></html>") == UploadKind::Refused);
  CHECK(kind_of("a.svg", "<svg/>") == UploadKind::Refused);
  CHECK(kind_of("a.txt", std::string("hi\0there", 8)) == UploadKind::Refused);
  CHECK(kind_of("a.txt", "bad \xFF utf8") == UploadKind::Refused);
  CHECK(kind_of("a.exe", "%PDF-1.4") == UploadKind::Refused);
  CHECK(kind_of("a.exe.", "%PDF-1.4") == UploadKind::Refused);
  CHECK(kind_of("a.EXE", pad("\xFF\xD8\xFF\xE0")) == UploadKind::Refused);  // a photo's bytes do not help a blocked name
  CHECK(kind_of("a.jpg", "#!/bin/sh\necho") == UploadKind::Refused);
  CHECK(kind_of("a.txt", "MZ text") == UploadKind::Refused);
  CHECK(kind_of("a.ps1 ", "hello") == UploadKind::Refused);
  CHECK(kind_of("a.bat", "hello") == UploadKind::Refused);
  CHECK(kind_of("a.mht", "hello") == UploadKind::Refused);
  CHECK(kind_of("a.lnk", "hello") == UploadKind::Refused);
  CHECK(kind_of("a.webp.exe", pad(std::string("RIFF\x10\0\0\0WEBP", 12))) == UploadKind::Refused);
}

TEST_CASE("phone upload: a text check reads 64 KB and tolerates a UTF-8 sequence cut at the end") {
  CHECK(check_bytes("a.txt") == kTextCheckBytes);
  CHECK(check_bytes("A.CSV") == kTextCheckBytes);
  CHECK(check_bytes("a.pdf") == kSniffBytes);
  // a long text file: the head ends inside a 3-byte character
  std::string big(kTextCheckBytes - 1, 'a');
  big += "\xE2\x9C\x93";  // a check mark that straddles the cut
  const std::string head = big.substr(0, kTextCheckBytes);
  CHECK(classify_upload("big.txt", head, big.size()).kind == UploadKind::Document);
  CHECK(classify_upload("big.txt", head, head.size()).kind == UploadKind::Refused);  // the same head as the whole file: cut off
  std::string nul_late(kTextCheckBytes - 1, 'a');
  nul_late += '\0';
  CHECK(classify_upload("big.txt", nul_late.substr(0, kTextCheckBytes), nul_late.size() + 10).kind == UploadKind::Refused);
}

TEST_CASE("phone upload: a document keeps its extension; a photo's is normalised") {
  CHECK(safe_document_name("Quarterly Report.PDF", S) == "Quarterly Report.pdf");
  CHECK(safe_document_name("../../etc/a.docx", S) == "a.docx");
  CHECK(safe_document_name("a.epub", S) == "a.epub");
  CHECK(safe_document_name("", S) == "photo-20260101-000000");  // empty: only documents get here with an extension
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
