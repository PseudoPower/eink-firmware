#pragma once
#include <memory>
#include "weread_reading.h"
#include "infra/image/raster_image.h"

namespace WeRead {
enum class Action { Open, Login, Logout, Refresh, Catalog, Covers, Read, CacheChapters, BuildEpub, ExportEpub,
                    Prefetch, Inspect, Remove, Library };
struct Request {
    Action action = Action::Open;
    Book book;
    Chapter chapter;
    int uid = -1;
    unsigned mount = 0;
    bool local_only = false;
    std::shared_ptr<const Shelf> shelf;
    std::shared_ptr<const Catalog> catalog;
    size_t first = 0;
    size_t count = 0;
    std::string account;
};

struct CachedBook {
    size_t row;
    size_t chapters;
    size_t total;
    uint64_t bytes;
    bool epub;
};

struct Picture {
    size_t row;
    RasterImage image;
};

// Each publication is immutable. UI widgets must keep the owner of any
// borrowed LVGL image descriptor alive until the widget is removed.
struct Result {
    bool done = false;
    bool signed_in = false;
    bool online = false;
    std::string name;
    std::string account;
    std::string message;
    std::shared_ptr<const RasterImage> qr;
    std::shared_ptr<const Shelf> shelf;
    std::shared_ptr<const Catalog> catalog;
    std::vector<Picture> covers;
    std::vector<Picture> chapter_images;
    Position position;
    std::vector<Position> positions;  // aligned to this publication's shelf
    bool stored = false;
    std::vector<int> stored_uids;
    std::shared_ptr<const ChapterText> chapter;
    bool epub_ready = false;
    std::string epub_path;
    size_t stored_count = 0;  // interim batch publications omit the UID vector
    bool scanned = false;
    bool retry = false;
    unsigned mount = 0;
    uint64_t cache_bytes = 0;
    uint64_t free_bytes = UINT64_MAX;
    std::vector<CachedBook> library;
    std::string exported_path;
    size_t progress_done = 0;
    size_t progress_total = 0;
    int reader_flags = -1;
    int font_mode = -1;  // -1 unchanged, 0 auto/SD BookFont, 25/30 built-in size
};

// Progress writes share the serialized storage path, but survive page navigation.
enum class SaveState { Pending, Saved, Failed };
using SaveTicket = std::shared_ptr<std::atomic<SaveState>>;
SaveTicket SavePosition(const std::string& account, const Book& book, Position position);
void SaveFontMode(int mode);
constexpr int kFooter = 1, kPrefetch = 2;
void SaveReaderFlags(int flags);

// UI thread only. Replacing or cancelling a request detaches old publications.
bool Start(Request request);
void Cancel();
std::shared_ptr<const Result> Take();
}  // namespace WeRead
