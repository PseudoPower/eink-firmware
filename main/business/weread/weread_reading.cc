#include "weread_reading.h"
#include "../reader/vertical_text.h"
#include <algorithm>
#include <cstring>
#include <new>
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

bool Valid(const std::string& s) {
    if (s.empty() || s.size() > kMaxTextBytes) return false;
    bool ink = false;
    for (size_t i = 0; i < s.size();) {
        const auto cp = Next(s, i);
        if (!cp) return false;
        ink |= cp > 32 && cp != 0x3000 && cp != 0xfeff;
    }
    return ink;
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

// Both the ESP32-S31 and host fixtures are little endian. No struct padding on disk.
uint32_t Checksum(const void* data, size_t n) {
    return crc32(0, static_cast<const Bytef*>(data), n);
}
bool End(FILE* f) { return std::fgetc(f) == EOF && !std::ferror(f); }
}  // namespace

wr_err_t FetchText(wr_client_t* client, const std::atomic<bool>& stop, const Book& book, int uid,
                   ChapterText& out) {
    if (stop.load()) return WR_ERR_ABORTED;
    wr_book_t input{};
    if (book.id.empty() || book.id.size() >= sizeof(input.book_id) || uid < 0 ||
        book.format == WR_FORMAT_PDF) return WR_ERR_INVALID_ARG;
    std::memcpy(input.book_id, book.id.data(), book.id.size());
    input.version = book.version;
    input.format = book.format;
    wr_download_opts_t opts{};
    opts.strip_html_to_text = true;
    Sink sink{stop, {}};
    const auto rc = wr_book_download_chapter(client, &input, uid, &opts, Sink::Append, &sink);
    if (stop.load()) return WR_ERR_ABORTED;
    if (sink.full) return WR_ERR_NOMEM;
    if (rc != WR_OK) return rc;
    auto& text = sink.data;
    if (!Valid(text)) return WR_ERR_ARCHIVE;
    // CRLF and repeated HTML paragraph separators each consume just one break.
    size_t used = 0;
    for (size_t i = text.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == '\r') c = '\n';
        if (c == '\n' && (!used || text[used - 1] == '\n')) continue;
        text[used++] = c == '\t' ? ' ' : c;
    }
    while (used && text[used - 1] == '\n') --used;
    text.resize(used);
    out.text.swap(text);
    return WR_OK;
}

bool WriteSnapshot(FILE* f, const ChapterText& chapter) {
    const auto& s = chapter.text;
    if (!Valid(s)) return false;
    const uint32_t header[] = {0x31545257, uint32_t(s.size()), Checksum(s.data(), s.size())}; // WRT1
    return std::fwrite(header, sizeof(header), 1, f) == 1 && std::fwrite(s.data(), 1, s.size(), f) == s.size();
}

bool ReadSnapshot(FILE* f, ChapterText& chapter) {
    uint32_t header[3];
    if (std::fread(header, sizeof(header), 1, f) != 1 || header[0] != 0x31545257 ||
        !header[1] || header[1] > kMaxTextBytes) return false;
    std::string s(header[1], '\0');
    if (std::fread(s.data(), 1, s.size(), f) != s.size() || !End(f) ||
        Checksum(s.data(), s.size()) != header[2] || !Valid(s)) return false;
    chapter.text.swap(s);
    return true;
}

bool WriteSnapshot(FILE* f, const Position& pos) {
    if (pos.uid < 0 || pos.offset >= kMaxTextBytes) return false;
    uint32_t data[4] = {0x31505257, uint32_t(pos.uid), pos.offset, 0}; // WRP1
    data[3] = Checksum(data, 12);
    return std::fwrite(data, sizeof(data), 1, f) == 1;
}

bool ReadSnapshot(FILE* f, Position& pos) {
    uint32_t data[4];
    if (std::fread(data, sizeof(data), 1, f) != 1 || !End(f) || data[0] != 0x31505257 ||
        data[1] > INT32_MAX || data[2] >= kMaxTextBytes || data[3] != Checksum(data, 12)) return false;
    pos = {int(data[1]), data[2]};
    return true;
}

Pagination Paginate(const std::string& text, int width, size_t rows, Measure measure, const void* font) {
    Pagination result{{}, std::max<size_t>(1, rows)};
    for (size_t pos = 0; pos < text.size();) {
        const size_t start = pos;
        result.lines.push_back(start);
        VerticalBreakState breaks;
        int used = 0;
        while (pos < text.size()) {
            const size_t before = pos;
            const uint32_t cp = Next(text, pos);
            if (cp == '\n') break;
            breaks.Observe(cp, before, before - start, true);
            const int advance = std::max(1, measure(cp, font));
            if (used + advance > width && before > start) {
                pos = breaks.valid ? breaks.offset : before;
                break;
            }
            used += advance;
        }
    }
    return result;
}

size_t Pagination::PageAt(uint32_t offset) const {
    if (lines.empty()) return 0;
    return (std::upper_bound(lines.begin(), lines.end(), offset) - lines.begin() - 1) / rows;
}

std::string Pagination::Page(const std::string& text, size_t page) const {
    std::string out;
    for (size_t i = page * rows; i < std::min(lines.size(), (page + 1) * rows); ++i) {
        size_t end = i + 1 < lines.size() ? lines[i + 1] : text.size();
        if (end > lines[i] && text[end - 1] == '\n') --end;
        if (i != page * rows) out.push_back('\n');
        out.append(text, lines[i], end - lines[i]);
    }
    return out;
}
}  // namespace WeRead
