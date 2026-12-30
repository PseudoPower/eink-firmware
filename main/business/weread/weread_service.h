#pragma once
#include <memory>
#include "weread_reading.h"
#include "infra/image/raster_image.h"

namespace WeRead {
enum class Action { Open, Login, Logout, Refresh, Catalog, Covers, Read, CacheChapters, BuildEpub, ExportEpub,
                    Prefetch, Inspect, Remove, Library, Progress, Handoff };
struct Request {
    Action action = Action::Open;
    Book book;
    Chapter chapter;
    int uid = -1;
    unsigned mount = 0;
    bool local_only = false;
    bool repair = false;
    bool cache_wrt = false;  // CacheChapters, independent of rich downloads
    bool fast_open = false;
    bool show_images = true;
    int reader_flags = -1;
    int64_t t_submit_us = 0;
    wr_progress_t expected{};
    Position local{};
    int32_t units = -1;
    int chapter_idx = 0;
    int chapter_progress = 0;
    int book_progress = -1;
    int reading_time = 0;
    std::string summary;
    std::shared_ptr<const Shelf> shelf;
    std::shared_ptr<const Catalog> catalog;
    size_t first = 0;
    size_t count = 0;
    std::string account;
};

struct CacheHealth {
    size_t complete = 0, damaged = 0, missing = 0, restricted = 0;
    size_t local = 0;  // stale text with a verified local source
    bool bad_epub = false;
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
    std::string cover_key;
    std::shared_ptr<const RasterImage> image;
};

struct UploadNotice {
    std::string account, book_id;
    int book_version = 0;
    Position local;
    wr_progress_t cloud{};
    SyncOutcome outcome = SyncOutcome::Retry;
};

struct CloudCheckNotice {
    std::string account;
    std::string book_id;
    int book_version = 0;
    wr_progress_t cloud{};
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
    std::string restriction_note;
    std::shared_ptr<const RasterImage> qr;
    std::shared_ptr<const Shelf> shelf;
    std::shared_ptr<const Catalog> catalog;
    std::vector<Picture> covers;
    std::vector<Picture> chapter_images;
    Position position;
    std::vector<Position> positions;  // aligned to this publication's shelf
    wr_progress_t cloud{};
    bool cloud_checked = false, handoff = false;
    bool pending_sync = false, sync_conflict = false;
    bool stored = false;
    std::vector<int> stored_uids;   // readable locally, including WRT previews
    CacheHealth health;
    std::vector<int> repair_uids;   // sorted, excludes complete and declined chapters
    std::vector<int> offline_uids;  // verified WRC or WRZ, once per chapter
    std::vector<int> wrt_uids;      // verified full text for this edition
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
    bool fast_opened = false;
    size_t fast_open_index = SIZE_MAX;
    bool fast_open_cloud = false;
    int64_t t_submit_us = 0;
    int64_t t_worker_start_us = 0;
    int64_t t_publish_us = 0;
    int64_t svc_init_us = 0;
    int64_t svc_mark_us = 0;
    int64_t svc_toc_us = 0;
    int64_t svc_read_us = 0;
    int64_t svc_img_us = 0;
    std::string perf_src;
};

// Progress writes share the serialized storage path, but survive page navigation.
enum class SaveState { Pending, Saved, Failed };
using SaveTicket = std::shared_ptr<std::atomic<SaveState>>;
enum class SaveMode { Resume, Move, AdoptCloud, ManualOnly };
SaveTicket SavePosition(const std::string& account, const Book& book, SyncRecord record, SaveMode mode);
void SaveFontMode(int mode);
constexpr int kFooter = 1, kPrefetch = 2, kOpenCatalog = 4, kSortDefault = 8, kNoAutoUpload = 16;
void SaveReaderFlags(int flags);

// Background silent progress sync serialized on TaskDomain::WeRead (never cancels active reads).
bool DrainProgressAsync(const std::string& account, std::shared_ptr<const Shelf> shelf);
bool ProgressOnline();
void CheckProgressAsync(const std::string& account, const Book& book);
void CancelUploads();
bool TakeUploadNotice(UploadNotice& out);
bool TakeCloudCheckNotice(CloudCheckNotice& out);

// UI thread only. Replacing or cancelling a request detaches old publications.
void SetWakeCallback(void (*cb)());
bool Start(Request request);
void Cancel();
std::shared_ptr<const Result> Take();
}  // namespace WeRead
