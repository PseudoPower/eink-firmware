#pragma once
#include <memory>
#include "weread_reading.h"
#include "infra/image/raster_image.h"

namespace WeRead {
enum class Action { Open, Login, Logout, Refresh, Catalog, Covers, Read, CacheChapters, BuildEpub, ExportEpub };
struct Request {
    Action action = Action::Open;
    Book book;
    Chapter chapter;
    int uid = -1;
    std::shared_ptr<const Shelf> shelf;
    std::shared_ptr<const Catalog> catalog;
    size_t first = 0;
    size_t count = 0;
    std::string account;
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
    bool stored = false;
    std::vector<int> stored_uids;
    std::shared_ptr<const ChapterText> chapter;
    bool epub_ready = false;
    std::string epub_path;
    uint32_t epub_bytes = 0;
    std::string exported_path;
    size_t progress_done = 0;
    size_t progress_total = 0;
    int font_mode = -1;  // -1 unchanged, 0 auto/SD BookFont, 25/30 built-in size
};

// Progress writes share the serialized storage path, but survive page navigation.
enum class SaveState { Pending, Saved, Failed };
using SaveTicket = std::shared_ptr<std::atomic<SaveState>>;
SaveTicket SavePosition(const std::string& account, const Book& book, Position position);
void SaveFontMode(int mode);

// UI thread only. Replacing or cancelling a request detaches old publications.
bool Start(Request request);
void Cancel();
std::shared_ptr<const Result> Take();
}  // namespace WeRead
