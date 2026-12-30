#include "weread_reading.h"
#include "../reader/vertical_text.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <new>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace WeRead {
namespace {
// Reject malformed, truncated or non-scalar UTF-8 before giving a string to LVGL.
uint32_t Next(const std::string& s, size_t& at) {
    const uint8_t b = s[at++];
    if (b < 0x80) return b;
    if (b < 0xc2 || b > 0xf4) return 0;
    const int n = b < 0xe0 ? 1 : b < 0xf0 ? 2 : 3;
    uint32_t cp = b & (0x3f >> n);
    for (int i = 0; i < n; ++i) {
        if (at >= s.size() || (s[at] & 0xc0) != 0x80) return 0;
        cp = (cp << 6) | (s[at++] & 63);
    }
    if ((n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) ||
        (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff) return 0;
    return cp;
}

bool IsZeroWidthFormat(uint32_t cp) {
    return cp == 0x00adu || cp == 0xfeffu ||
           (cp >= 0x200bu && cp <= 0x200fu) ||
           (cp >= 0x202au && cp <= 0x202eu) ||
           (cp >= 0x2060u && cp <= 0x206fu) ||
           (cp >= 0xfe00u && cp <= 0xfe0fu);
}

bool IsBlankCodepoint(uint32_t cp) {
    return cp <= 32 || cp == 0x00a0u || cp == 0x3000u || cp == 0x202fu || cp == 0x205fu ||
           (cp >= 0x2000u && cp <= 0x200au) || IsZeroWidthFormat(cp);
}

bool Valid(const std::string& s) {
    if (s.empty() || s.size() > kMaxTextBytes) return false;
    bool ink = false;
    for (size_t i = 0; i < s.size();) {
        const auto cp = Next(s, i);
        if (!cp) return false;
        ink |= !IsBlankCodepoint(cp);
    }
    return ink;
}

bool ValidUtf8AllowEmpty(const std::string& s) {
    if (s.size() > kMaxTextBytes) return false;
    for (size_t i = 0; i < s.size();) {
        if (!Next(s, i)) return false;
    }
    return true;
}

bool HasLeadingIndent(const std::string& text, size_t pos) {
    if (pos + 3 <= text.size() && text.compare(pos, 3, "\xe3\x80\x80") == 0) return true;
    if (pos + 2 <= text.size() && text[pos] == ' ' && text[pos + 1] == ' ') return true;
    return false;
}

void AppendNormalizedInline(std::string& dst, const std::string& src, size_t offset, size_t length, size_t limit) {
    const size_t end = std::min(src.size(), offset + length);
    for (size_t i = offset; i < end && dst.size() < limit;) {
        const size_t start = i;
        const uint32_t cp = Next(src, i);
        if (!cp || IsZeroWidthFormat(cp)) continue;
        if (cp == '\r' || cp == '\n' || cp == 0x2028u || cp == 0x2029u) {
            if (!dst.empty() && dst.back() != ' ' && dst.back() != '\n') dst.push_back(' ');
            continue;
        }
        if (cp == 0x2003u) {
            if (dst.size() + 3 <= limit) dst.append("\xe3\x80\x80", 3);
            continue;
        }
        if (cp == '\t' || cp == 0x00a0u || cp == 0x202fu || cp == 0x205fu ||
            (cp >= 0x2000u && cp <= 0x200au)) {
            dst.push_back(' ');
            continue;
        }
        if (cp == 0x2011u) {
            dst.push_back('-');
            continue;
        }
        const size_t n = i - start;
        if (dst.size() + n > limit) break;
        dst.append(src, start, n);
    }
}

std::string CleanSnippet(const char* raw, size_t max_len) {
    if (!raw || !*raw) return {};
    std::string tmp(raw, strnlen(raw, max_len * 2));
    if (!ValidUtf8AllowEmpty(tmp)) return {};
    std::string out;
    out.reserve(std::min(tmp.size(), max_len));
    AppendNormalizedInline(out, tmp, 0, tmp.size(), max_len);
    while (!out.empty() && out.back() == ' ') out.pop_back();
    size_t lead = 0;
    while (lead < out.size() && out[lead] == ' ') ++lead;
    if (lead) out.erase(0, lead);
    return out;
}

ImageOrigin MapImageSource(wr_image_source_t src) {
    switch (src) {
        case WR_IMAGE_EPUB: return ImageOrigin::Epub;
        case WR_IMAGE_OFFLINE: return ImageOrigin::Offline;
        case WR_IMAGE_CACHE:
        case WR_IMAGE_EMBEDDED:
        case WR_IMAGE_TAR:
        case WR_IMAGE_REMOTE: return ImageOrigin::Cache;
        default: return ImageOrigin::None;
    }
}

struct Sink {
    const std::atomic<bool>& stop;
    std::string data;
    bool full = false;

    static bool Append(const uint8_t* bytes, size_t n, void* ctx) noexcept {
        auto& self = *static_cast<Sink*>(ctx);
        if (self.stop.load()) return false;
        if (!n) return true;
        if (n <= kMaxTextBytes - self.data.size()) {
            try {
                self.data.append(reinterpret_cast<const char*>(bytes), n);
                return true;
            } catch (const std::bad_alloc&) {}
        }
        self.full = true;
        return false;
    }
};

struct RichCollector {
    const std::atomic<bool>& stop;
    std::string raw;
    ChapterText chapter;
    bool in_heading = false;
    uint8_t heading_level = 1;
    uint32_t heading_start = 0;
    size_t resolved_images = 0;
    bool full = false;
    bool saw_elements = false;

    void EnsureBreak() {
        if (!chapter.text.empty() && chapter.text.back() != '\n' && chapter.text.size() < kMaxTextBytes) {
            chapter.text.push_back('\n');
        }
    }

    static bool OnText(const uint8_t* bytes, size_t n, void* ctx) noexcept {
        auto& self = *static_cast<RichCollector*>(ctx);
        if (self.stop.load()) return false;
        if (!n) return true;
        if (n <= kMaxTextBytes - self.raw.size()) {
            try {
                self.raw.append(reinterpret_cast<const char*>(bytes), n);
                return true;
            } catch (const std::bad_alloc&) {}
        }
        self.full = true;
        return false;
    }

    static bool OnElement(const wr_element_t* e, void* ctx) noexcept {
        auto& self = *static_cast<RichCollector*>(ctx);
        if (self.stop.load()) return false;
        if (!e) return true;
        self.saw_elements = true;
        try {
            switch (e->type) {
                case WR_ELEMENT_PARAGRAPH_BEGIN:
                    self.EnsureBreak();
                    self.in_heading = false;
                    break;
                case WR_ELEMENT_HEADING:
                    self.EnsureBreak();
                    self.in_heading = true;
                    self.heading_level = static_cast<uint8_t>(std::clamp(e->level, 1, 6));
                    self.heading_start = static_cast<uint32_t>(self.chapter.text.size());
                    break;
                case WR_ELEMENT_TEXT:
                    if (e->offset + e->length <= self.raw.size()) {
                        AppendNormalizedInline(self.chapter.text, self.raw, e->offset, e->length, kMaxTextBytes);
                    }
                    break;
                case WR_ELEMENT_LINE_BREAK:
                    self.EnsureBreak();
                    break;
                case WR_ELEMENT_PARAGRAPH_END:
                    if (self.in_heading && self.chapter.text.size() > self.heading_start) {
                        while (self.chapter.text.size() > self.heading_start &&
                               (self.chapter.text.back() == ' ' || self.chapter.text.back() == '\n')) {
                            self.chapter.text.pop_back();
                        }
                        if (self.chapter.text.size() > self.heading_start) {
                            self.chapter.headings.push_back(
                                {self.heading_start,
                                 static_cast<uint32_t>(self.chapter.text.size() - self.heading_start),
                                 self.heading_level});
                        }
                    }
                    self.in_heading = false;
                    self.EnsureBreak();
                    break;
                case WR_ELEMENT_FOOTNOTE:
                    if (self.chapter.footnotes.size() < kMaxFootnotes) {
                        std::string note = CleanSnippet(e->note, 1024);
                        if (!note.empty()) {
                            const uint32_t off = static_cast<uint32_t>(self.chapter.text.size());
                            const std::string tag = "[注" + std::to_string(self.chapter.footnotes.size() + 1) + "]";
                            if (self.chapter.text.size() + tag.size() <= kMaxTextBytes) {
                                self.chapter.text.append(tag);
                                self.chapter.footnotes.push_back({off, std::move(note)});
                            }
                        }
                    }
                    break;
                case WR_ELEMENT_IMAGE:
                case WR_ELEMENT_INLINE_IMAGE:
                    if (self.chapter.images.size() < kMaxChapterImages) {
                        const bool is_inline = (e->type == WR_ELEMENT_INLINE_IMAGE);
                        if (!is_inline) self.EnsureBreak();
                        ChapterImage img;
                        img.text_offset = static_cast<uint32_t>(self.chapter.text.size());
                        img.alt = CleanSnippet(e->alt, 192);
                        img.is_inline = is_inline;
                        self.chapter.images.push_back(std::move(img));
                    }
                    break;
            }
            return true;
        } catch (const std::bad_alloc&) {
            self.full = true;
            return false;
        }
    }

    static bool OnImage(const wr_image_ref_t* ref, void* ctx) noexcept {
        auto& self = *static_cast<RichCollector*>(ctx);
        if (self.stop.load()) return false;
        if (!ref) return true;
        try {
            if (self.resolved_images < self.chapter.images.size()) {
                auto& img = self.chapter.images[self.resolved_images++];
                img.key = ref->key;
                img.origin = MapImageSource(ref->source);
                if (img.alt.empty() && ref->alt) img.alt = CleanSnippet(ref->alt, 192);
            } else if (self.chapter.images.size() < kMaxChapterImages) {
                ChapterImage img;
                img.text_offset = static_cast<uint32_t>(std::min<size_t>(ref->text_offset, self.chapter.text.size()));
                img.key = ref->key;
                img.origin = MapImageSource(ref->source);
                if (ref->alt) img.alt = CleanSnippet(ref->alt, 192);
                self.chapter.images.push_back(std::move(img));
                ++self.resolved_images;
            }
            return true;
        } catch (const std::bad_alloc&) {
            self.full = true;
            return false;
        }
    }

    wr_err_t Finalize(wr_err_t rc, ChapterText& out) {
        if (stop.load()) return WR_ERR_ABORTED;
        if (full) return WR_ERR_NOMEM;
        if (rc != WR_OK) return rc;
        if (!saw_elements && !raw.empty()) {
            chapter.text.swap(raw);
            NormalizeText(chapter.text);
        } else {
            while (!chapter.text.empty() && chapter.text.back() == '\n') chapter.text.pop_back();
            for (auto& img : chapter.images) {
                if (img.text_offset > chapter.text.size()) {
                    img.text_offset = static_cast<uint32_t>(chapter.text.size());
                }
            }
        }
        if (!ValidUtf8AllowEmpty(chapter.text)) return WR_ERR_ARCHIVE;
        if (chapter.text.empty() && chapter.images.empty()) return WR_ERR_ARCHIVE;
        if (chapter.images.empty() && !Valid(chapter.text)) return WR_ERR_ARCHIVE;
        chapter.rich = true;
        out = std::move(chapter);
        return WR_OK;
    }
};

bool IsHeadingAt(const ChapterText& chapter, uint32_t pos) {
    for (const auto& h : chapter.headings) {
        if (pos >= h.offset && pos < h.offset + h.length) return true;
        if (h.offset > pos) break;
    }
    return false;
}

void ComputeImageBox(const ChapterImage& img, int max_w, int max_h, int line_h, int& out_w, int& out_h) {
    if (img.is_inline) {
        const int cap_w = std::min(max_w, std::max(line_h * 3, 96));
        const int cap_h = std::min(max_h, std::max(line_h * 2, 72));
        if (img.width > 0 && img.height > 0) {
            int w = img.width, h = img.height;
            if (w > cap_w) { h = std::max(1, h * cap_w / w); w = cap_w; }
            if (h > cap_h) { w = std::max(1, w * cap_h / h); h = cap_h; }
            out_w = std::max(16, w);
            out_h = std::max(16, h);
        } else {
            out_w = std::min(max_w, line_h * 2);
            out_h = line_h + 4;
        }
        return;
    }
    if (img.width > 0 && img.height > 0) {
        // Keep crisp proportions without blowing up tiny diagrams.
        const int max_scale_w = img.width < 160 ? std::min(max_w, img.width * 2) : max_w;
        int w = img.width;
        int h = img.height;
        if (w > max_scale_w) {
            h = std::max(1, int(int64_t(h) * max_scale_w / w));
            w = max_scale_w;
        }
        if (h > max_h) {
            w = std::max(1, int(int64_t(w) * max_h / h));
            h = max_h;
        }
        out_w = std::clamp(w, 24, max_w);
        out_h = std::clamp(h, 24, max_h);
    } else if (!img.key.empty()) {
        out_w = std::min(max_w, 320);
        out_h = std::min(max_h, 200);
    } else {
        out_w = max_w;
        out_h = std::min(max_h, line_h + 16);
    }
}

// Both the ESP32-S31 and host fixtures are little endian. No struct padding on disk.
uint32_t Checksum(const void* data, size_t n) {
    return crc32(0, static_cast<const Bytef*>(data), n);
}
bool End(FILE* f) { return std::fgetc(f) == EOF && !std::ferror(f); }
}  // namespace

bool ParseImageDimensions(const uint8_t* data, size_t len, int& width, int& height) {
    return wr_image_probe_size(data, len, &width, &height);
}

bool ToClientOffset(const std::string& text, uint32_t bytes, int32_t& units) {
    if (bytes > text.size() || text.size() > kMaxTextBytes) return false;
    int32_t total = 0;
    for (size_t i = 0; i < bytes;) {
        const auto cp = Next(text, i);
        if (!cp || i > bytes) return false;
        total += cp > 0xffff ? 2 : 1;
    }
    units = total;
    return true;
}

bool ToLocalOffset(const std::string& text, int32_t units, uint32_t& bytes) {
    if (units < 0 || text.size() > kMaxTextBytes) return false;
    size_t i = 0;
    while (units && i < text.size()) {
        const auto cp = Next(text, i);
        if (!cp) return false;
        units -= cp > 0xffff ? 2 : 1;
        if (units < 0) return false;
    }
    if (units) return false;
    bytes = static_cast<uint32_t>(i);
    return true;
}

size_t CloudChapter(const Catalog& catalog, const wr_progress_t& position) {
    if (!position.present || position.chapter_uid < 0 || position.chapter_offset < 0) return SIZE_MAX;
    for (size_t i = 0; i < catalog.size(); ++i) {
        if (catalog[i].uid == position.chapter_uid) return i;
    }
    return SIZE_MAX;
}

bool SameProgress(const wr_progress_t& a, const wr_progress_t& b) {
    return a.present == b.present && a.chapter_uid == b.chapter_uid && a.chapter_idx == b.chapter_idx &&
           a.chapter_offset == b.chapter_offset && a.updated == b.updated && a.percent == b.percent;
}

void NormalizeText(std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        const size_t start = i;
        const uint32_t cp = Next(text, i);
        if (!cp || IsZeroWidthFormat(cp)) continue;
        if (cp == '\r' || cp == '\n' || cp == 0x2028u || cp == 0x2029u) {
            if (!out.empty() && out.back() != '\n') out.push_back('\n');
            continue;
        }
        if (cp == 0x2003u) {
            out.append("\xe3\x80\x80", 3);
            continue;
        }
        if (cp == '\t' || cp == 0x00a0u || cp == 0x202fu || cp == 0x205fu ||
            (cp >= 0x2000u && cp <= 0x200au)) {
            out.push_back(' ');
            continue;
        }
        if (cp == 0x2011u) {
            out.push_back('-');
            continue;
        }
        out.append(text, start, i - start);
    }
    while (!out.empty() && out.back() == '\n') out.pop_back();
    text.swap(out);
}

wr_err_t FetchText(wr_client_t* client, const std::atomic<bool>& stop, const Book& book, int uid,
                   ChapterText& out) {
    if (stop.load()) return WR_ERR_ABORTED;
    wr_book_t input{};
    if (book.id.empty() || book.id.size() >= sizeof(input.book_id) || uid < 0 ||
        book.format == WR_FORMAT_PDF) return WR_ERR_INVALID_ARG;
    FillWrBook(book, input);
    wr_download_opts_t opts{};
    opts.strip_html_to_text = true;
    Sink sink{stop, {}};
    const auto rc = wr_book_download_chapter(client, &input, uid, &opts, Sink::Append, &sink);
    if (stop.load()) return WR_ERR_ABORTED;
    if (sink.full) return WR_ERR_NOMEM;
    if (rc != WR_OK) return rc;
    auto& text = sink.data;
    if (!Valid(text)) return WR_ERR_ARCHIVE;
    NormalizeText(text);
    if (!Valid(text)) return WR_ERR_ARCHIVE;
    out = {};
    out.text.swap(text);
    return WR_OK;
}

wr_err_t ReadLocalEpubChapter(wr_client_t* client, const std::atomic<bool>& stop, const Book& book, int uid,
                              ChapterText& out) {
    if (stop.load()) return WR_ERR_ABORTED;
    if (book.id.empty() || uid < 0 || book.format == WR_FORMAT_PDF) return WR_ERR_INVALID_ARG;
    wr_book_t input{};
    FillWrBook(book, input);
    RichCollector collector{stop, {}, {}, false, 1, 0, 0, false, false};
    wr_reader_t reader{nullptr, RichCollector::OnText, RichCollector::OnImage, &collector};
    const auto rc = wr_epub_read_chapter(client, &input, uid, &reader, RichCollector::OnElement);
    return collector.Finalize(rc, out);
}

wr_err_t ReadOfflineChapter(wr_client_t* client, const std::atomic<bool>& stop, const Book& book, int uid,
                            ChapterText& out) {
    if (stop.load()) return WR_ERR_ABORTED;
    if (book.id.empty() || uid < 0 || book.format == WR_FORMAT_PDF) return WR_ERR_INVALID_ARG;
    wr_book_t input{};
    FillWrBook(book, input);
    RichCollector collector{stop, {}, {}, false, 1, 0, 0, false, false};
    wr_reader_t reader{nullptr, RichCollector::OnText, RichCollector::OnImage, &collector};
    const auto rc = wr_offline_read_chapter(client, &input, uid, &reader, RichCollector::OnElement);
    return collector.Finalize(rc, out);
}

wr_err_t FetchRichChapter(wr_client_t* client, const std::atomic<bool>& stop, const Book& book,
                          const Chapter& ch, ChapterText& out) {
    if (stop.load()) return WR_ERR_ABORTED;
    if (book.id.empty() || ch.uid < 0 || book.format == WR_FORMAT_PDF) return WR_ERR_INVALID_ARG;
    if (book.format == WR_FORMAT_TXT) return FetchText(client, stop, book, ch.uid, out);
    wr_book_t wr_book{};
    wr_chapter_t wr_ch{};
    FillWrBook(book, wr_book);
    FillWrChapter(ch, wr_ch);
    wr_download_opts_t opts{};
    opts.strip_html_to_text = true;
    RichCollector collector{stop, {}, {}, false, 1, 0, 0, false, false};
    wr_reader_t reader{nullptr, RichCollector::OnText, RichCollector::OnImage, &collector};
    const auto rc = wr_book_read_elements(client, &wr_book, &wr_ch, &opts, &reader, RichCollector::OnElement);
    return collector.Finalize(rc, out);
}

bool WriteSnapshot(FILE* f, const ChapterText& chapter) {
    const auto& s = chapter.text;
    if (!Valid(s)) return false;
    const uint32_t header[] = {0x31545257, uint32_t(s.size()), Checksum(s.data(), s.size())};  // WRT1
    return std::fwrite(header, sizeof(header), 1, f) == 1 && std::fwrite(s.data(), 1, s.size(), f) == s.size();
}

bool ReadSnapshot(FILE* f, ChapterText& chapter) {
    uint32_t header[3];
    if (std::fread(header, sizeof(header), 1, f) != 1 || header[0] != 0x31545257 ||
        !header[1] || header[1] > kMaxTextBytes) return false;
    std::string s(header[1], '\0');
    if (std::fread(s.data(), 1, s.size(), f) != s.size() || !End(f) ||
        Checksum(s.data(), s.size()) != header[2] || !Valid(s)) return false;
    chapter = {};
    chapter.text.swap(s);
    return true;
}

namespace {
// 256 slots per v2 chapter bucket. Bind the slot to the UID and payload.
// A missing or torn slot just schedules the chapter again.
struct WrtEntry {
    uint32_t uid_plus_one, bytes, crc;
};
static_assert(sizeof(WrtEntry) == 12);

bool WrtEntryIo(const std::string& path, int uid, WrtEntry& entry, bool write) {
    const auto slash = path.rfind('/');
    if (uid < 0 || slash == std::string::npos) return false;
    const auto index = path.substr(0, slash + 1) + "wrt.idx";
    FILE* f = std::fopen(index.c_str(), write ? "r+b" : "rb");
    if (!f && write && errno == ENOENT) f = std::fopen(index.c_str(), "w+b");
    if (!f) return false;
    bool ok = std::fseek(f, long((uid % 256) * sizeof(entry)), SEEK_SET) == 0;
    if (write) {
        ok = ok && std::fwrite(&entry, sizeof(entry), 1, f) == 1 &&
             !std::fflush(f) && !fsync(fileno(f));
    } else {
        ok = ok && std::fread(&entry, sizeof(entry), 1, f) == 1;
    }
    return !std::fclose(f) && ok;
}

bool ReadWrtPrimary(const std::string& path, ChapterText& text) {
    std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(path.c_str(), "rb"), std::fclose);
    return file && ReadSnapshot(file.get(), text);
}
}  // namespace

bool ConfirmWrt(const std::string& path, int uid, const ChapterText& source) {
    ChapterText disk;
    if (!ReadWrtPrimary(path, disk) || disk.text != source.text) return false;
    WrtEntry entry{uint32_t(uid) + 1, uint32_t(disk.text.size()), Checksum(disk.text.data(), disk.text.size())};
    return WrtEntryIo(path, uid, entry, true);
}

bool HasWrtReceipt(const std::string& path, int uid) {
    WrtEntry entry{};
    return WrtEntryIo(path, uid, entry, false) && entry.uid_plus_one == uint32_t(uid) + 1 &&
           entry.bytes && entry.bytes <= kMaxTextBytes;
}

bool VerifiedWrt(const std::string& path, int uid) {
    WrtEntry entry{};
    if (!WrtEntryIo(path, uid, entry, false) || entry.uid_plus_one != uint32_t(uid) + 1) return false;
    ChapterText disk;
    return ReadWrtPrimary(path, disk) && disk.text.size() == entry.bytes &&
           Checksum(disk.text.data(), disk.text.size()) == entry.crc;
}

std::vector<size_t> MissingChapters(const Catalog& chapters, const std::vector<int>& ids,
                                    size_t first, size_t count) {
    std::vector<size_t> todo;
    if (first >= chapters.size()) return todo;
    const size_t end = count ? first + std::min(count, chapters.size() - first) : chapters.size();
    for (size_t i = first; i < end; ++i) {
        if (!std::binary_search(ids.begin(), ids.end(), chapters[i].uid)) todo.push_back(i);
    }
    return todo;
}

std::string BatchProgress::RestrictionNote() const {
    if (!restricted) return {};
    return "离线受限 " + std::to_string(restricted) + " 章，首个在目录第 " +
           std::to_string(first_restricted) + " 章";
}

std::string BatchProgress::Summary() const {
    if (restricted && restricted == Done()) return "本次未新增缓存，可返回目录尝试在线阅读";
    std::string message = "新增 " + std::to_string(saved) + " 章";
    if (skipped > restricted) message += "，需购买 " + std::to_string(skipped - restricted) + " 章";
    if (failed) message += "，失败 " + std::to_string(failed) + " 章";
    return message;
}

BatchProgress RunBatch(const Catalog& chapters, const std::vector<size_t>& todo,
                       const std::atomic<bool>& stop, const CacheOne& save) {
    BatchProgress progress;
    unsigned consecutive_errors = 0;
    for (const auto index : todo) {
        if (stop.load()) break;
        const auto rc = save(chapters.at(index), progress);
        // The offline API can decline individual chapters. Keep scanning
        // the requested window without retrying them through online reading.
        if (rc == WR_OK || rc == WR_ERR_NEED_PAY || rc == WR_ERR_CRYPTO) {
            consecutive_errors = 0;
            if (rc == WR_OK) ++progress.saved;
            else ++progress.skipped;
            if (rc == WR_ERR_CRYPTO) {
                if (!progress.restricted) progress.first_restricted = index + 1;
                ++progress.restricted;
            }
        } else if (rc == WR_ERR_AUTH_EXPIRED || rc == WR_ERR_NOT_LOGGED_IN || rc == WR_ERR_CAPTCHA_REQUIRED ||
                   rc == WR_ERR_BOOK_VERSION || rc == WR_ERR_BOOK_SOLDOUT || rc == WR_ERR_STORAGE ||
                   rc == WR_ERR_ABORTED || rc == WR_ERR_NOMEM) {
            progress.error = rc;
            break;
        } else {
            ++progress.failed;
            if (++consecutive_errors >= 3) {
                progress.error = rc;
                break;
            }
        }
    }
    return progress;
}

static bool ValidSummary(const Position& p) {
    return p.chapter && p.chapter <= p.chapters && p.chapters <= 16384 &&
           p.page && p.page <= p.pages && p.pages <= kMaxTextBytes && p.sequence;
}

bool SameAnchor(const Position& a, const Position& b) {
    return a.sequence && a.sequence == b.sequence && a.uid == b.uid && a.offset == b.offset;
}

bool AtTarget(const SyncRecord& r, const wr_progress_t& c) {
    return c.present && c.chapter_uid == r.local.uid && r.units >= 0 && c.chapter_offset == r.units;
}

bool Reconcile(SyncRecord& disk, const SyncRecord& sent, SyncOutcome outcome, const wr_progress_t& observed) {
    if (!disk.pending || disk.known != sent.known || !SameProgress(disk.base, sent.base)) return false;
    if (outcome == SyncOutcome::Conflict) {
        disk.blocked = true;
        return true;
    }
    if (outcome != SyncOutcome::Confirmed || !AtTarget(sent, observed)) return false;
    // An in-flight acknowledgment advances the baseline for later turns
    // but cannot acknowledge a newer page.
    disk.known = true;
    disk.base = observed;
    disk.blocked = false;
    disk.pending = !SameAnchor(disk.local, sent.local);
    disk.reading_time = disk.pending ? std::max(0, disk.reading_time - sent.reading_time) : 0;
    return true;
}

static bool ValidSync(const SyncRecord& r) {
    const auto& p = r.local;
    const auto& b = r.base;
    return ValidSummary(p) && p.uid >= 0 && p.offset < kMaxTextBytes && p.updated >= 0 &&
           r.units >= 0 && uint32_t(r.units) <= p.offset && r.chapter_idx > 0 &&
           r.chapter_progress >= 0 && r.chapter_progress <= 100 && r.book_progress >= -1 &&
           r.book_progress <= 100 && r.reading_time >= 0 && r.reading_time <= 600 &&
           (!r.blocked || r.pending) && b.chapter_uid >= -1 && b.chapter_offset >= 0 &&
           b.percent >= 0 && b.percent <= 100 && b.updated >= 0;
}

// WRQ1 is a write-ahead record for the WRP bookmark. Encode fixed-width words,
// independently of struct padding, with both halves of each 64-bit timestamp.
bool WriteSnapshot(FILE* f, const SyncRecord& r) {
    if (!ValidSync(r)) return false;
    const auto& p = r.local;
    const auto& b = r.base;
    const uint32_t flags = r.pending | (r.blocked << 1) | (r.known << 2) | (b.present << 3);
    uint32_t w[] = {0x31515257, uint32_t(p.uid), p.offset, p.chapter, p.chapters, p.page, p.pages,
                    p.sequence, uint32_t(p.updated), uint32_t(p.updated >> 32), flags, uint32_t(r.units),
                    uint32_t(r.chapter_idx), uint32_t(r.chapter_progress), uint32_t(r.book_progress),
                    uint32_t(r.reading_time), uint32_t(b.chapter_uid), uint32_t(b.chapter_idx),
                    uint32_t(b.chapter_offset), uint32_t(b.percent), uint32_t(b.updated),
                    uint32_t(b.updated >> 32), 0};
    w[22] = Checksum(w, sizeof(w) - 4);
    return std::fwrite(w, sizeof(w), 1, f) == 1;
}

bool ReadSnapshot(FILE* f, SyncRecord& out) {
    uint32_t w[23]{};
    if (std::fread(w, sizeof(w), 1, f) != 1 || !End(f) || w[0] != 0x31515257 || w[10] > 15 ||
        w[22] != Checksum(w, sizeof(w) - 4)) return false;
    SyncRecord r;
    r.local = {int(w[1]), w[2], w[3], w[4], w[5], w[6], w[7], int64_t(w[8] | uint64_t(w[9]) << 32)};
    r.pending = w[10] & 1;
    r.blocked = w[10] & 2;
    r.known = w[10] & 4;
    r.units = int32_t(w[11]);
    r.chapter_idx = int(w[12]);
    r.chapter_progress = int(w[13]);
    r.book_progress = int(w[14]);
    r.reading_time = int(w[15]);
    r.base = {bool(w[10] & 8), int32_t(w[16]), int32_t(w[17]), int32_t(w[18]), int32_t(w[19]),
              int64_t(w[20] | uint64_t(w[21]) << 32)};
    if (!ValidSync(r)) return false;
    out = r;
    return true;
}

SyncOutcome SyncOnce(wr_client_t* client, const Book& book, const SyncRecord& r, const char* timezone,
                     const char* summary, const std::function<bool()>& guard,
                     wr_progress_t& observed, wr_err_t& rc) {
    rc = wr_book_get_progress(client, book.id.c_str(), &observed);
    if (rc != WR_OK) return SyncOutcome::Retry;
    if (AtTarget(r, observed)) return SyncOutcome::Confirmed;
    // No last-writer-wins heuristic. A missing baseline permits creation only.
    // Even equal timestamps can mask two different offsets or a remote reset.
    const bool shelf_has_position = book.cloud_uid > 0 || book.cloud_index > 0 ||
                                    book.cloud_offset > 0 || book.progress > 0;
    if (r.blocked || (!observed.present && !r.known && shelf_has_position) ||
        (r.known ? !SameProgress(r.base, observed) : observed.present))
        return SyncOutcome::Conflict;
    if (!ValidSync(r) || !guard()) return SyncOutcome::Stale;
    wr_progress_update_t update{book.version, r.local.uid, r.chapter_idx, r.units,
                                r.chapter_progress, r.book_progress, r.reading_time, summary, timezone};
    rc = wr_book_update_progress(client, book.id.c_str(), &update);
    if (rc != WR_OK) return SyncOutcome::Retry;
    rc = wr_book_get_progress(client, book.id.c_str(), &observed);
    return rc == WR_OK && AtTarget(r, observed) ? SyncOutcome::Confirmed : SyncOutcome::Unverified;
}

int64_t NormalizeTimestampSec(int64_t ts) {
    if (ts <= 0) return 0;
    return ts > 100000000000LL ? (ts / 1000LL) : ts;
}

wr_progress_t ShelfCloudHint(const Book& book) {
    wr_progress_t p{};
    p.present = book.cloud_uid > 0;
    p.chapter_uid = book.cloud_uid;
    p.chapter_idx = book.cloud_index;
    p.chapter_offset = book.cloud_offset;
    p.percent = book.progress;
    p.updated = book.cloud_updated;
    return p;
}

bool CloudIsNewerThanLocal(const wr_progress_t& cloud, const Position& local, int32_t local_units) {
    if (!cloud.present || cloud.chapter_uid <= 0) return false;
    if (local.uid < 0) return true;
    const bool same_chapter = (cloud.chapter_uid == local.uid);
    if (same_chapter && local_units >= 0 && cloud.chapter_offset == local_units) return false;
    const int64_t cloud_ts = NormalizeTimestampSec(cloud.updated);
    const int64_t local_ts = NormalizeTimestampSec(local.updated);
    if (local_ts > 0) {
        return cloud_ts > local_ts;
    }
    // Legacy WRP1/WRP2 without local timestamp: adopt cloud when it is ahead.
    if (cloud_ts <= 0) return false;
    if (!same_chapter) {
        if (local.chapter == 0) return true;
        return cloud.chapter_idx > static_cast<int>(local.chapter);
    }
    return local_units >= 0 && cloud.chapter_offset > local_units;
}

void SortShelfByRecency(Shelf& shelf, std::vector<Position>& positions) {
    const size_t n = shelf.size();
    if (positions.size() != n) positions.resize(n);
    if (n <= 1) return;
    std::vector<size_t> order(n);
    for (size_t i = 0; i < n; ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        const int64_t ta = std::max(NormalizeTimestampSec(positions[a].updated),
                                    NormalizeTimestampSec(shelf[a].cloud_updated));
        const int64_t tb = std::max(NormalizeTimestampSec(positions[b].updated),
                                    NormalizeTimestampSec(shelf[b].cloud_updated));
        if (ta != tb) return ta > tb;
        if (positions[a].sequence != positions[b].sequence) return positions[a].sequence > positions[b].sequence;
        return shelf[a].shelf_order < shelf[b].shelf_order;
    });
    Shelf sorted_shelf;
    std::vector<Position> sorted_pos;
    sorted_shelf.reserve(n);
    sorted_pos.reserve(n);
    for (size_t idx : order) {
        sorted_shelf.emplace_back(std::move(shelf[idx]));
        sorted_pos.emplace_back(positions[idx]);
    }
    shelf.swap(sorted_shelf);
    positions.swap(sorted_pos);
}

void SortShelfByDefaultOrder(Shelf& shelf, std::vector<Position>& positions) {
    const size_t n = shelf.size();
    if (positions.size() != n) positions.resize(n);
    if (n <= 1) return;
    std::vector<size_t> order(n);
    for (size_t i = 0; i < n; ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return shelf[a].shelf_order < shelf[b].shelf_order;
    });
    Shelf sorted_shelf;
    std::vector<Position> sorted_pos;
    sorted_shelf.reserve(n);
    sorted_pos.reserve(n);
    for (size_t idx : order) {
        sorted_shelf.emplace_back(std::move(shelf[idx]));
        sorted_pos.emplace_back(positions[idx]);
    }
    shelf.swap(sorted_shelf);
    positions.swap(sorted_pos);
}

static bool CopyFileAtomically(const std::string& src, const std::string& dst) {
    FILE* in = std::fopen(src.c_str(), "rb");
    if (!in) return false;
    const std::string tmp = dst + ".mig";
    FILE* out = std::fopen(tmp.c_str(), "wb");
    if (!out) {
        std::fclose(in);
        return false;
    }
    uint8_t buf[4096];
    bool ok = true;
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), in)) > 0) {
        if (std::fwrite(buf, 1, n, out) != n) {
            ok = false;
            break;
        }
    }
    if (std::ferror(in) || std::ferror(out) || std::fflush(out) != 0 || fsync(fileno(out)) != 0) ok = false;
    std::fclose(in);
    if (std::fclose(out) != 0) ok = false;
    if (ok && std::rename(tmp.c_str(), dst.c_str()) == 0) return true;
    unlink(tmp.c_str());
    return false;
}

static bool MergeDirectoryContents(const std::string& src, const std::string& dst, int depth) {
    if (depth > 4) return false;
    struct stat dst_st{};
    if (stat(dst.c_str(), &dst_st) != 0) {
        if (mkdir(dst.c_str(), 0755) != 0 && errno != EEXIST) return false;
    } else if (!S_ISDIR(dst_st.st_mode)) {
        return false;
    }
    DIR* dir = opendir(src.c_str());
    if (!dir) return false;
    std::vector<std::string> entries;
    while (auto* de = readdir(dir)) {
        if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0) continue;
        entries.emplace_back(de->d_name);
    }
    closedir(dir);

    bool all_ok = true;
    for (const auto& name : entries) {
        const std::string s = src + "/" + name;
        const std::string d = dst + "/" + name;
        struct stat st{};
        if (stat(s.c_str(), &st) != 0) {
            all_ok = false;
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            struct stat dst_child{};
            if (stat(d.c_str(), &dst_child) != 0 && errno == ENOENT) {
                if (std::rename(s.c_str(), d.c_str()) == 0) continue;
            }
            if (!MergeDirectoryContents(s, d, depth + 1)) all_ok = false;
        } else if (S_ISREG(st.st_mode)) {
            struct stat dst_child{};
            if (stat(d.c_str(), &dst_child) == 0) {
                // Never resolve two different progress histories by deletion.
                if (!S_ISREG(dst_child.st_mode) || name.find(".wrp") != std::string::npos ||
                    name.find(".wrq") != std::string::npos) {
                    all_ok = false;
                    continue;
                }
                if (unlink(s.c_str()) != 0 && errno != ENOENT) all_ok = false;
            } else if (errno != ENOENT) {
                all_ok = false;
            } else if (std::rename(s.c_str(), d.c_str()) != 0) {
                if (!CopyFileAtomically(s, d) || (unlink(s.c_str()) != 0 && errno != ENOENT)) all_ok = false;
            }
        }
    }
    if (all_ok && rmdir(src.c_str()) != 0 && errno != ENOENT) all_ok = false;
    return all_ok;
}

bool MigrateWeReadDirectory(const std::string& src, const std::string& dst) {
    if (src.empty() || dst.empty() || src == dst) return true;
    struct stat src_st{};
    if (stat(src.c_str(), &src_st) != 0) return errno == ENOENT;
    if (!S_ISDIR(src_st.st_mode)) return true;

    struct stat dst_st{};
    if (stat(dst.c_str(), &dst_st) != 0 && errno == ENOENT) {
        if (std::rename(src.c_str(), dst.c_str()) == 0) return true;
    }
    return MergeDirectoryContents(src, dst, 0);
}

bool WriteSnapshot(FILE* f, const Position& pos) {
    if (pos.uid < 0 || pos.offset >= kMaxTextBytes || pos.updated < 0) return false;
    if (!pos.sequence && !pos.chapter && !pos.chapters && !pos.page && !pos.pages && !pos.updated) {
        uint32_t data[] = {0x31505257, uint32_t(pos.uid), pos.offset, 0};  // WRP1
        data[3] = Checksum(data, 12);
        return std::fwrite(data, sizeof(data), 1, f) == 1;
    }
    if (!ValidSummary(pos)) return false;
    if (!pos.updated) {
        uint32_t data[] = {0x32505257, uint32_t(pos.uid), pos.offset, pos.chapter, pos.chapters,
                           pos.page, pos.pages, pos.sequence, 0};  // WRP2
        data[8] = Checksum(data, 32);
        return std::fwrite(data, sizeof(data), 1, f) == 1;
    }
    const uint64_t ts = static_cast<uint64_t>(pos.updated);
    uint32_t data[] = {0x33505257, uint32_t(pos.uid), pos.offset, pos.chapter, pos.chapters,
                       pos.page, pos.pages, pos.sequence,
                       uint32_t(ts & 0xffffffffu), uint32_t(ts >> 32), 0};  // WRP3
    data[10] = Checksum(data, 40);
    return std::fwrite(data, sizeof(data), 1, f) == 1;
}

bool ReadSnapshot(FILE* f, Position& pos) {
    uint32_t data[11]{};
    if (std::fread(data, 4, 3, f) != 3 || data[1] > INT32_MAX || data[2] >= kMaxTextBytes) return false;
    const bool v2 = data[0] == 0x32505257;
    const bool v3 = data[0] == 0x33505257;
    const size_t words = v3 ? 11 : (v2 ? 9 : 4);
    if ((!v2 && !v3 && data[0] != 0x31505257) || std::fread(data + 3, 4, words - 3, f) != words - 3 ||
        !End(f) || data[words - 1] != Checksum(data, 4 * (words - 1))) return false;
    Position p{int(data[1]), data[2]};
    if (v2 || v3) {
        const int64_t ts = v3 ? static_cast<int64_t>(uint64_t(data[8]) | (uint64_t(data[9]) << 32)) : 0;
        if (ts < 0) return false;
        p = {p.uid, p.offset, data[3], data[4], data[5], data[6], data[7], ts};
        if (!ValidSummary(p)) return false;
    }
    pos = p;
    return true;
}

Pagination Paginate(const ChapterText& chapter, const LayoutConfig& config, Measure measure, const void* font) {
    Pagination result;
    const auto& text = chapter.text;
    if ((text.empty() && chapter.images.empty()) || config.width <= 0 || config.line_height <= 0 || !measure) {
        return result;
    }
    const int line_h = std::max(1, config.line_height);
    const int line_gap = std::max(0, config.line_gap);
    const int para_gap = std::max(0, config.para_gap);
    const int page_h = std::max(line_h, config.height);
    const int indent_px = (config.indent_px > 0 && config.indent_px < config.width / 2) ? config.indent_px : 0;
    const int max_img_h = config.max_image_height > 0
                              ? std::min(page_h, config.max_image_height)
                              : std::max(line_h * 3, (page_h * 55) / 100);

    size_t img_idx = 0;
    int y = 0;

    auto emit_images_up_to = [&](size_t offset) {
        while (img_idx < chapter.images.size() && chapter.images[img_idx].text_offset <= offset) {
            const auto& img = chapter.images[img_idx];
            if (config.show_images && (!img.is_inline || !img.key.empty())) {
                int dw = 0, dh = 0;
                ComputeImageBox(img, config.width, max_img_h, line_h, dw, dh);
                if (result.pages.empty()) {
                    result.pages.push_back(0);
                    y = 0;
                }
                const bool first_on_page = result.lines.size() == result.pages.back();
                const int img_gap = std::max(line_gap, para_gap / 2);
                int img_y = y + (first_on_page ? 0 : img_gap);
                if (!first_on_page && img_y + dh > page_h) {
                    result.pages.push_back(static_cast<uint32_t>(result.lines.size()));
                    img_y = 0;
                }
                LayoutLine item{};
                item.offset = static_cast<uint32_t>(img.text_offset);
                item.length = 0;
                item.x = static_cast<int16_t>(std::max(0, (config.width - dw) / 2));
                item.y = static_cast<int16_t>(img_y);
                item.image_index = static_cast<int16_t>(img_idx);
                item.draw_w = static_cast<int16_t>(dw);
                item.draw_h = static_cast<int16_t>(dh);
                result.lines.push_back(item);
                y = img_y + dh + img_gap;
            }
            ++img_idx;
        }
    };

    bool at_para_start = true;
    for (size_t pos = 0; pos < text.size();) {
        emit_images_up_to(pos);
        const size_t start = pos;
        const bool is_heading = IsHeadingAt(chapter, static_cast<uint32_t>(start));
        const int line_x =
            (!is_heading && at_para_start && indent_px > 0 && !HasLeadingIndent(text, pos)) ? indent_px : 0;
        const int avail_w = std::max(1, config.width - line_x);
        VerticalBreakState breaks;
        int used = 0;
        size_t line_end = start;
        bool wrapped = false;
        bool next_para = true;
        while (pos < text.size()) {
            const size_t before = pos;
            const uint32_t cp = Next(text, pos);
            if (!cp) break;
            if (cp == '\n') {
                line_end = before;
                next_para = true;
                break;
            }
            breaks.Observe(cp, before, before - start, true);
            const int advance = std::max(1, measure(cp, font) + config.letter_gap);
            if (used + advance > avail_w && before > start) {
                pos = breaks.valid ? breaks.offset : before;
                line_end = pos;
                wrapped = true;
                next_para = false;
                break;
            }
            used += advance;
            line_end = pos;
        }
        if (wrapped && pos < text.size() && text[pos] == '\n') {
            ++pos;
            wrapped = false;
            next_para = true;
        }
        if (result.pages.empty()) {
            result.pages.push_back(0);
            y = 0;
        }
        const bool first_on_page = result.lines.size() == result.pages.back();
        const int gap_before = at_para_start && !first_on_page ? para_gap : 0;
        int line_y = y + gap_before;
        if (!first_on_page && line_y + line_h > page_h) {
            result.pages.push_back(static_cast<uint32_t>(result.lines.size()));
            line_y = 0;
        }
        LayoutLine line{};
        line.offset = static_cast<uint32_t>(start);
        line.length = static_cast<uint32_t>(line_end - start);
        line.x = static_cast<int16_t>(line_x);
        line.y = static_cast<int16_t>(line_y);
        line.para_start = at_para_start;
        line.wrapped = wrapped && !is_heading;
        line.image_index = -1;
        line.heading = is_heading;
        result.lines.push_back(line);
        y = line_y + line_h + line_gap + (is_heading && next_para ? para_gap / 2 : 0);
        at_para_start = next_para;
    }
    emit_images_up_to(text.size());
    return result;
}

Pagination Paginate(const std::string& text, const LayoutConfig& config, Measure measure, const void* font) {
    ChapterText plain;
    plain.text = text;
    return Paginate(plain, config, measure, font);
}

Pagination Paginate(const std::string& text, int width, size_t rows, Measure measure, const void* font) {
    LayoutConfig cfg;
    cfg.width = width;
    cfg.height = static_cast<int>(std::max<size_t>(1, rows));
    cfg.line_height = 1;
    cfg.line_gap = 0;
    cfg.para_gap = 0;
    cfg.indent_px = 0;
    cfg.letter_gap = 0;
    return Paginate(text, cfg, measure, font);
}

size_t Pagination::PageAt(uint32_t offset) const {
    if (pages.empty()) return 0;
    auto it = std::upper_bound(pages.begin(), pages.end(), offset, [&](uint32_t off, uint32_t idx) {
        return off < lines[idx].offset;
    });
    return it == pages.begin() ? 0 : static_cast<size_t>((it - pages.begin()) - 1);
}

std::string Pagination::Page(const std::string& text, size_t page) const {
    std::string out;
    const size_t begin = PageBegin(page);
    const size_t end = PageEnd(page);
    for (size_t i = begin; i < end; ++i) {
        if (lines[i].image_index >= 0) continue;
        if (!out.empty()) out.push_back('\n');
        out.append(text, lines[i].offset, lines[i].length);
    }
    return out;
}

std::vector<size_t> Pagination::PageFootnotes(const ChapterText& chapter, size_t page) const {
    std::vector<size_t> out;
    if (chapter.footnotes.empty() || page >= pages.size()) return out;
    const size_t begin = PageBegin(page);
    const size_t end = PageEnd(page);
    if (begin >= end) return out;
    const uint32_t range_begin = lines[begin].offset;
    uint32_t range_end = range_begin;
    for (size_t i = begin; i < end; ++i) {
        range_end = std::max<uint32_t>(range_end, lines[i].offset + lines[i].length);
    }
    const uint32_t next_page_start =
        page + 1 < pages.size() ? lines[pages[page + 1]].offset : static_cast<uint32_t>(chapter.text.size());
    const uint32_t limit = std::max(range_end, next_page_start);
    for (size_t i = 0; i < chapter.footnotes.size(); ++i) {
        const uint32_t off = chapter.footnotes[i].text_offset;
        const bool in_range = (page + 1 < pages.size()) ? (off >= range_begin && off < limit)
                                                        : (off >= range_begin && off <= limit);
        if (in_range) out.push_back(i);
    }
    return out;
}
}  // namespace WeRead
