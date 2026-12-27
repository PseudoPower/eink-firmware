#pragma once
#include "weread_library.h"

namespace WeRead {
constexpr size_t kMaxTextBytes = 512 * 1024;

struct ChapterText {
    std::string text;
};

struct Position {
    int uid = -1;
    uint32_t offset = 0;  // UTF-8 byte offset of the first visible line
};

wr_err_t FetchText(wr_client_t*, const std::atomic<bool>& stop, const Book&, int uid, ChapterText&);
bool WriteSnapshot(FILE*, const ChapterText&);
bool ReadSnapshot(FILE*, ChapterText&);
bool WriteSnapshot(FILE*, const Position&);
bool ReadSnapshot(FILE*, Position&);

struct Pagination {
    std::vector<uint32_t> lines;
    size_t rows = 1;
    size_t Pages() const { return (lines.size() + rows - 1) / rows; }
    size_t PageAt(uint32_t offset) const;
    uint32_t Start(size_t page) const { return lines.at(page * rows); }
    std::string Page(const std::string& text, size_t page) const;
};

// Measure glyphs only on the UI thread. Keep offsets rather than a copy per page.
using Measure = int (*)(uint32_t, const void*);
Pagination Paginate(const std::string& text, int width, size_t rows, Measure measure, const void* font);
}  // namespace WeRead
