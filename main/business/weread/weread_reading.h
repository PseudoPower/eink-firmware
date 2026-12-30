#pragma once
#include <functional>
#include "weread_library.h"

namespace WeRead {
constexpr size_t kMaxTextBytes = 512 * 1024;
constexpr size_t kMaxFootnotes = 128;
constexpr size_t kMaxChapterImages = 256;

enum class ImageOrigin : uint8_t { None, Cache, Offline, Epub };

struct ChapterHeading {
    uint32_t offset = 0;
    uint32_t length = 0;
    uint8_t level = 1;
};

struct ChapterFootnote {
    uint32_t text_offset = 0;
    std::string note;
};

struct ChapterImage {
    uint32_t text_offset = 0;
    std::string key;
    std::string alt;
    ImageOrigin origin = ImageOrigin::None;
    bool is_inline = false;
    int width = 0;
    int height = 0;
};

struct ChapterText {
    std::string text;
    std::vector<ChapterHeading> headings;
    std::vector<ChapterFootnote> footnotes;
    std::vector<ChapterImage> images;
    bool rich = false;
    ChapterText() = default;
    explicit ChapterText(std::string t) : text(std::move(t)) {}
};

struct Position {
    int uid = -1;
    uint32_t offset = 0;  // UTF-8 anchor, independent of pagination
    uint32_t chapter = 0, chapters = 0, page = 0, pages = 0;  // one-based summary
    uint32_t sequence = 0;  // relative recency, even without a synchronized clock
    int64_t updated = 0;    // Unix seconds when saved (0 for legacy WRP1/WRP2 or unsynced clock)
};

// One durable record per account and book edition. The cloud baseline is frozen
// while local changes are outstanding. Never persist session credentials or text.
struct SyncRecord {
    Position local;
    int32_t units = -1;
    int chapter_idx = 0, chapter_progress = 0, book_progress = -1, reading_time = 0;
    bool pending = false, blocked = false, known = false;
    wr_progress_t base{};
};

enum class SyncOutcome { Retry, Conflict, Confirmed, Unverified, Stale };
bool SameAnchor(const Position&, const Position&);
bool AtTarget(const SyncRecord&, const wr_progress_t&);
bool Reconcile(SyncRecord& disk, const SyncRecord& sent, SyncOutcome outcome, const wr_progress_t& observed);
bool WriteSnapshot(FILE*, const SyncRecord&);
bool ReadSnapshot(FILE*, SyncRecord&);
// The guard re-checks cancellation and SD ownership immediately before POST.
SyncOutcome SyncOnce(wr_client_t*, const Book&, const SyncRecord&, const char* timezone,
                     const char* summary, const std::function<bool()>& guard,
                     wr_progress_t& observed, wr_err_t& rc);

int64_t NormalizeTimestampSec(int64_t ts);
wr_progress_t ShelfCloudHint(const Book& book);
bool CloudIsNewerThanLocal(const wr_progress_t& cloud, const Position& local, int32_t local_units);
void SortShelfByRecency(Shelf& shelf, std::vector<Position>& positions);
void SortShelfByDefaultOrder(Shelf& shelf, std::vector<Position>& positions);

// Atomically move or recursively merge a legacy WeRead cache directory into dst.
// Returns true if src does not exist or was completely migrated and removed.
bool MigrateWeReadDirectory(const std::string& src, const std::string& dst);

// Count is a stable window starting at first. Zero means the entire remainder.
// Rebuilding the plan after a pause can only select missing chapters in this window.
std::vector<size_t> MissingChapters(const Catalog&, const std::vector<int>& sorted_uids,
                                    size_t first, size_t count);

// Online fallback snapshots may be previews. Only an offline source can
// certify the exact WRT1 payload in a chapter bucket's completion index.
bool ConfirmWrt(const std::string& path, int uid, const ChapterText& source);
// A surviving index entry identifies a missing primary that can be rebuilt.
bool HasWrtReceipt(const std::string& path, int uid);
bool VerifiedWrt(const std::string& path, int uid);

struct BatchProgress {
    size_t saved = 0, skipped = 0, failed = 0;
    // A subset of skipped, with the first one-based position in the catalog.
    size_t restricted = 0, first_restricted = 0;
    wr_err_t error = WR_OK;
    size_t Done() const { return saved + skipped + failed; }
    std::string RestrictionNote() const;
    std::string Summary() const;
};

using CacheOne = std::function<wr_err_t(const Chapter&, const BatchProgress&)>;
BatchProgress RunBatch(const Catalog&, const std::vector<size_t>& todo,
                       const std::atomic<bool>& stop, const CacheOne& save);

// Local page anchors use UTF-8 bytes. The client reads text positions as UTF-16
// code units. Never split a scalar, or accept an offset outside this chapter.
bool ToClientOffset(const std::string& text, uint32_t bytes, int32_t& units);
bool ToLocalOffset(const std::string& text, int32_t units, uint32_t& bytes);
size_t CloudChapter(const Catalog& catalog, const wr_progress_t& position);
bool SameProgress(const wr_progress_t& a, const wr_progress_t& b);

void NormalizeText(std::string& text);
bool ParseImageDimensions(const uint8_t* data, size_t len, int& width, int& height);

wr_err_t FetchText(wr_client_t*, const std::atomic<bool>& stop, const Book&, int uid, ChapterText&);
wr_err_t ReadLocalEpubChapter(wr_client_t*, const std::atomic<bool>& stop, const Book&, int uid, ChapterText&);
wr_err_t ReadOfflineChapter(wr_client_t*, const std::atomic<bool>& stop, const Book&, int uid, ChapterText&);
wr_err_t FetchRichChapter(wr_client_t*, const std::atomic<bool>& stop, const Book&, const Chapter&, ChapterText&);

bool WriteSnapshot(FILE*, const ChapterText&);
bool ReadSnapshot(FILE*, ChapterText&);
bool WriteSnapshot(FILE*, const Position&);
bool ReadSnapshot(FILE*, Position&);

struct LayoutConfig {
    int width = 0;
    int height = 0;
    int line_height = 30;
    int line_gap = 6;
    int para_gap = 0;
    int indent_px = 0;
    int letter_gap = 0;
    bool show_images = true;
    int max_image_height = 0;  // 0 -> auto (55% of page height)
};

struct LayoutLine {
    uint32_t offset = 0;
    uint32_t length = 0;
    int16_t x = 0;
    int16_t y = 0;
    bool para_start = false;
    bool wrapped = false;
    int16_t image_index = -1;  // >= 0 for an illustration block referencing chapter.images[image_index]
    int16_t draw_w = 0;
    int16_t draw_h = 0;
    bool heading = false;
};

struct Pagination {
    std::vector<LayoutLine> lines;
    std::vector<uint32_t> pages;
    size_t Pages() const { return pages.size(); }
    size_t PageAt(uint32_t offset) const;
    uint32_t Start(size_t page) const { return lines.at(pages.at(page)).offset; }
    size_t PageBegin(size_t page) const { return pages.at(page); }
    size_t PageEnd(size_t page) const { return page + 1 < pages.size() ? pages[page + 1] : lines.size(); }
    std::string Page(const std::string& text, size_t page) const;
    std::vector<size_t> PageFootnotes(const ChapterText& chapter, size_t page) const;
};

// Measure glyphs only on the UI thread. Keep offsets rather than a copy per page.
using Measure = int (*)(uint32_t, const void*);
Pagination Paginate(const ChapterText& chapter, const LayoutConfig& config, Measure measure, const void* font);
Pagination Paginate(const std::string& text, const LayoutConfig& config, Measure measure, const void* font);
Pagination Paginate(const std::string& text, int width, size_t rows, Measure measure, const void* font);
}  // namespace WeRead
