#include "weread_library.h"
#include <algorithm>
#include <cstring>
#include <new>
#include <utility>
#include <weread/weread_reader.h>
#include <weread/weread_store.h>

namespace WeRead {
namespace {
constexpr size_t kBatch = 20;
constexpr size_t kMaxBooks = 4096;
constexpr size_t kMaxChapters = 16384;

// C callbacks must never unwind through a C frame, even on allocation failure.
template <class Rows>
struct Collector {
    const std::atomic<bool>& stop;
    size_t limit;
    Rows rows;
    wr_err_t error = WR_OK;

    template <class Make>
    bool Append(Make make) noexcept {
        if (stop.load()) return false;
        if (rows.size() >= limit) {
            error = WR_ERR_NOMEM;
            return false;
        }
        try {
            rows.emplace_back(make());
            return true;
        } catch (const std::bad_alloc&) {
            error = WR_ERR_NOMEM;
            return false;
        }
    }
};

using Ids = Collector<std::vector<std::string>>;
bool AddId(const wr_shelf_id_t* item, void* ctx) {
    if (item->type != 0) return true;
    return static_cast<Ids*>(ctx)->Append([&] { return item->book_id; });
}

bool AddBook(const wr_book_t* item, void* ctx) {
    return static_cast<Collector<Shelf>*>(ctx)->Append([&] {
        char key[WR_IMAGE_KEY_LEN] = {};
        wr_book_cover_key(item, key);
        return Book{item->book_id, item->title, item->author, key, item->cover,
                    item->version, item->chapter_size, std::clamp<int>(item->progress_percent, 0, 100), item->format,
                    item->progress_chapter_uid, item->progress_chapter_idx, item->progress_chapter_offset,
                    item->read_update_time};
    });
}

bool AddChapter(const wr_chapter_t* item, void* ctx) {
    return static_cast<Collector<Catalog>*>(ctx)->Append([&] {
        return Chapter{item->title, item->tar, item->chapter_uid, item->chapter_idx, item->level, item->paid};
    });
}
}  // namespace

void FillWrBook(const Book& book, wr_book_t& out) {
    out = {};
    std::snprintf(out.book_id, sizeof(out.book_id), "%s", book.id.c_str());
    std::snprintf(out.title, sizeof(out.title), "%s", book.title.c_str());
    std::snprintf(out.author, sizeof(out.author), "%s", book.author.c_str());
    std::snprintf(out.cover, sizeof(out.cover), "%s", book.cover_url.c_str());
    out.version = book.version;
    out.chapter_size = book.chapters;
    out.progress_percent = book.progress;
    out.format = book.format == WR_FORMAT_UNKNOWN ? WR_FORMAT_EPUB : book.format;
}

void FillWrChapter(const Chapter& ch, wr_chapter_t& out) {
    out = {};
    out.chapter_uid = ch.uid;
    out.chapter_idx = ch.index;
    out.level = ch.level;
    out.paid = ch.paid;
    std::snprintf(out.title, sizeof(out.title), "%s", ch.title.c_str());
    std::snprintf(out.tar, sizeof(out.tar), "%s", ch.tar.c_str());
}

wr_err_t FetchShelf(wr_client_t* client, const std::atomic<bool>& stop, Shelf& out) {
    if (stop.load()) return WR_ERR_ABORTED;
    Ids ids{stop, kMaxBooks, {}};
    auto rc = wr_shelf_sync_ids(client, 0, AddId, &ids, nullptr, nullptr);
    if (rc != WR_OK) return ids.error != WR_OK ? ids.error : rc;
    Collector<Shelf> books{stop, kMaxBooks, {}};
    books.rows.reserve(ids.rows.size());
    for (size_t i = 0; i < ids.rows.size(); i += kBatch) {
        if (stop.load()) return WR_ERR_ABORTED;
        const char* batch[kBatch];
        const size_t n = std::min(kBatch, ids.rows.size() - i);
        for (size_t j = 0; j < n; ++j) batch[j] = ids.rows[i + j].c_str();
        const size_t before = books.rows.size();
        rc = wr_shelf_fetch_books(client, batch, n, AddBook, &books);
        if (rc != WR_OK) return books.error != WR_OK ? books.error : rc;
        // An entire missing batch must not replace an intact snapshot.
        if (books.rows.size() == before) return WR_ERR_JSON;
        for (size_t k = before; k < books.rows.size(); ++k) {
            if (std::find(batch, batch + n, books.rows[k].id) == batch + n) return WR_ERR_JSON;
        }
    }
    if (stop.load()) return WR_ERR_ABORTED;
    for (size_t i = 0; i < books.rows.size(); ++i) books.rows[i].shelf_order = i;
    out.swap(books.rows);
    return WR_OK;
}

wr_err_t FetchCatalog(wr_client_t* client, const std::atomic<bool>& stop, const Book& book, Catalog& out) {
    if (stop.load()) return WR_ERR_ABORTED;
    Collector<Catalog> chapters{stop, kMaxChapters, {}};
    auto rc = wr_book_get_chapters(client, book.id.c_str(), 0, AddChapter, &chapters, nullptr);
    if (rc != WR_OK) return chapters.error != WR_OK ? chapters.error : rc;
    if (stop.load()) return WR_ERR_ABORTED;
    if (chapters.rows.empty() && book.chapters > 0) return WR_ERR_JSON;
    out.swap(chapters.rows);
    return WR_OK;
}

bool WriteSnapshot(FILE* f, const Shelf& rows) {
    if (!f || rows.size() > kMaxBooks) return false;
    auto next = [](size_t idx, wr_book_t* wb, void* ctx) noexcept -> bool {
        const auto& b = static_cast<const Shelf*>(ctx)->at(idx);
        std::snprintf(wb->book_id, sizeof(wb->book_id), "%s", b.id.c_str());
        std::snprintf(wb->title, sizeof(wb->title), "%s", b.title.c_str());
        std::snprintf(wb->author, sizeof(wb->author), "%s", b.author.c_str());
        if (!b.cover_key.empty()) {
            std::snprintf(wb->cover, sizeof(wb->cover), "%s", b.cover_key.c_str());
        } else if (!b.cover_url.empty()) {
            std::snprintf(wb->cover, sizeof(wb->cover), "%s", b.cover_url.c_str());
        }
        wb->version = b.version;
        wb->chapter_size = b.chapters;
        wb->progress_percent = std::clamp(b.progress, 0, 100);
        wb->format = b.format;
        wb->progress_chapter_uid = b.cloud_uid;
        wb->progress_chapter_idx = b.cloud_index;
        wb->progress_chapter_offset = b.cloud_offset;
        wb->read_update_time = b.cloud_updated;
        return true;
    };
    return wr_store_write_shelf_stream(f, rows.size(), next, const_cast<Shelf*>(&rows)) == WR_OK;
}

bool WriteSnapshot(FILE* f, const Catalog& rows) {
    if (!f || rows.size() > kMaxChapters) return false;
    auto next = [](size_t idx, wr_chapter_t* wch, void* ctx) noexcept -> bool {
        FillWrChapter(static_cast<const Catalog*>(ctx)->at(idx), *wch);
        return true;
    };
    return wr_store_write_catalog_stream(f, rows.size(), next, const_cast<Catalog*>(&rows)) == WR_OK;
}

bool ReadSnapshot(FILE* f, Shelf& out) {
    if (!f) return false;
    struct Ctx {
        Shelf rows;
        bool oom = false;
    } ctx;
    auto cb = [](const wr_book_t* item, void* p) noexcept -> bool {
        auto* c = static_cast<Ctx*>(p);
        try {
            Book b;
            b.id = item->book_id;
            b.title = item->title;
            b.author = item->author;
            b.cover_key = item->cover;
            b.version = item->version;
            b.chapters = item->chapter_size;
            b.progress = item->progress_percent;
            b.format = item->format;
            b.cloud_uid = item->progress_chapter_uid;
            b.cloud_index = item->progress_chapter_idx;
            b.cloud_offset = item->progress_chapter_offset;
            b.cloud_updated = item->read_update_time;
            b.shelf_order = c->rows.size();
            c->rows.push_back(std::move(b));
            return true;
        } catch (const std::bad_alloc&) {
            c->oom = true;
            return false;
        }
    };
    if (wr_store_read_shelf_fp(f, cb, &ctx) != WR_OK || ctx.oom) return false;
    out.swap(ctx.rows);
    return true;
}

bool ReadSnapshot(FILE* f, Catalog& out) {
    if (!f) return false;
    struct Ctx {
        Catalog rows;
        bool oom = false;
    } ctx;
    auto cb = [](const wr_chapter_t* item, void* p) noexcept -> bool {
        auto* c = static_cast<Ctx*>(p);
        try {
            c->rows.push_back(Chapter{item->title, {}, item->chapter_uid, item->chapter_idx,
                                      item->level, item->paid});
            return true;
        } catch (const std::bad_alloc&) {
            c->oom = true;
            return false;
        }
    };
    if (wr_store_read_catalog_fp(f, cb, &ctx) != WR_OK || ctx.oom) return false;
    out.swap(ctx.rows);
    return true;
}
}  // namespace WeRead
