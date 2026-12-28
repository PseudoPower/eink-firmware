#include "weread_library.h"
#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <utility>
#include <cJSON.h>
#include <zlib.h>
#include <weread/weread_reader.h>

namespace WeRead {
namespace {
constexpr size_t kBatch = 20;
constexpr size_t kMaxBooks = 4096;
constexpr size_t kMaxChapters = 16384;
constexpr size_t kLineSize = 4096;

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

using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

bool Encode(cJSON* j, const Book& b) {
    return cJSON_AddStringToObject(j, "id", b.id.c_str()) && cJSON_AddStringToObject(j, "title", b.title.c_str()) &&
           cJSON_AddStringToObject(j, "author", b.author.c_str()) && cJSON_AddStringToObject(j, "cover", b.cover_key.c_str()) &&
           cJSON_AddNumberToObject(j, "version", b.version) && cJSON_AddNumberToObject(j, "count", b.chapters) &&
           cJSON_AddNumberToObject(j, "progress", b.progress) && cJSON_AddNumberToObject(j, "format", b.format) &&
           cJSON_AddNumberToObject(j, "cloudUid", b.cloud_uid) && cJSON_AddNumberToObject(j, "cloudIdx", b.cloud_index) &&
           cJSON_AddNumberToObject(j, "cloudOffset", b.cloud_offset) && cJSON_AddNumberToObject(j, "cloudTime", b.cloud_updated);
}

bool Encode(cJSON* j, const Chapter& ch) {
    return cJSON_AddStringToObject(j, "title", ch.title.c_str()) && cJSON_AddNumberToObject(j, "uid", ch.uid) &&
           cJSON_AddNumberToObject(j, "index", ch.index) && cJSON_AddNumberToObject(j, "level", ch.level) &&
           cJSON_AddBoolToObject(j, "paid", ch.paid);
}

bool Text(const cJSON* j, const char* name, size_t cap, std::string& dest) {
    const char* s = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, name));
    if (!s || std::strlen(s) >= cap) return false;
    dest = s;
    return true;
}

bool Number(const cJSON* j, const char* name, int& dest) {
    const auto* v = cJSON_GetObjectItemCaseSensitive(j, name);
    if (!cJSON_IsNumber(v) || v->valuedouble != v->valueint) return false;
    dest = v->valueint;
    return true;
}

bool Decode(const cJSON* j, Book& b) {
    // Older shelf snapshots omit the format. libweread defaults unknown to EPUB.
    int format = WR_FORMAT_UNKNOWN;
    if (cJSON_HasObjectItem(j, "format") &&
        (!Number(j, "format", format) || format < WR_FORMAT_UNKNOWN || format > WR_FORMAT_PDF)) return false;
    b.format = static_cast<wr_book_format_t>(format);
    if (cJSON_HasObjectItem(j, "cloudUid")) {
        auto* t = cJSON_GetObjectItemCaseSensitive(j, "cloudTime");
        if (!Number(j, "cloudUid", b.cloud_uid) || !Number(j, "cloudIdx", b.cloud_index) ||
            !Number(j, "cloudOffset", b.cloud_offset) || !cJSON_IsNumber(t) ||
            !(t->valuedouble >= 0 && t->valuedouble < 9e15)) return false;
        b.cloud_updated = static_cast<int64_t>(t->valuedouble);
        if (t->valuedouble != b.cloud_updated) return false;
    }
    return Text(j, "id", WR_MAX_BOOK_ID_LEN, b.id) && !b.id.empty() &&
           Text(j, "title", WR_MAX_TITLE_LEN, b.title) && Text(j, "author", WR_MAX_AUTHOR_LEN, b.author) &&
           Text(j, "cover", WR_IMAGE_KEY_LEN, b.cover_key) &&
           (b.cover_key.empty() || (b.cover_key.size() == WR_IMAGE_KEY_LEN - 1 &&
             b.cover_key.find_first_not_of("0123456789abcdef") == std::string::npos)) &&
           Number(j, "version", b.version) && Number(j, "count", b.chapters) &&
           Number(j, "progress", b.progress) && b.progress >= 0 && b.progress <= 100;
}

bool Decode(const cJSON* j, Chapter& ch) {
    const auto* paid = cJSON_GetObjectItemCaseSensitive(j, "paid");
    ch.paid = cJSON_IsTrue(paid);
    return cJSON_IsBool(paid) && Text(j, "title", WR_MAX_TITLE_LEN, ch.title) &&
           Number(j, "uid", ch.uid) && Number(j, "index", ch.index) && Number(j, "level", ch.level);
}

template <class Rows>
bool Save(FILE* file, const Rows& rows, const char* kind) {
    auto buf = std::make_unique<char[]>(kLineSize);
    if (std::fprintf(file, "{\"schema\":1,\"kind\":\"%s\",\"rows\":%u}\n", kind, unsigned(rows.size())) < 0)
        return false;
    uLong crc = 0;
    for (const auto& row : rows) {
        Json doc(cJSON_CreateObject(), cJSON_Delete);
        if (!doc || !Encode(doc.get(), row) || !cJSON_PrintPreallocated(doc.get(), buf.get(), kLineSize, false))
            return false;
        crc = crc32(crc, reinterpret_cast<const Bytef*>(buf.get()), std::strlen(buf.get()));
        if (std::fputs(buf.get(), file) < 0 || std::fputc('\n', file) == EOF) return false;
    }
    return std::fprintf(file, "{\"crc\":\"%08lx\"}\n", crc) > 0 && !std::ferror(file);
}

template <class Rows>
bool Load(FILE* file, Rows& out, const char* kind, int limit) {
    auto buf = std::make_unique<char[]>(kLineSize);
    auto next = [&]() -> Json {
        if (!std::fgets(buf.get(), kLineSize, file)) return {nullptr, cJSON_Delete};
        const size_t n = std::strlen(buf.get());
        if (!n || buf[n - 1] != '\n') return {nullptr, cJSON_Delete};
        buf[n - 1] = 0;
        return {cJSON_ParseWithOpts(buf.get(), nullptr, true), cJSON_Delete};
    };
    Json header = next();
    int schema = 0, size = 0;
    std::string type;
    if (!header || !Number(header.get(), "schema", schema) || schema != 1 ||
        !Text(header.get(), "kind", 16, type) || type != kind || !Number(header.get(), "rows", size) ||
        size < 0 || size > limit) return false;
    Rows rows;
    rows.reserve(size);
    uLong crc = 0;
    for (int i = 0; i < size; ++i) {
        Json doc = next();
        if (!doc || !Decode(doc.get(), rows.emplace_back())) return false;
        crc = crc32(crc, reinterpret_cast<const Bytef*>(buf.get()), std::strlen(buf.get()));
    }
    char expected[32];
    std::snprintf(expected, sizeof(expected), "{\"crc\":\"%08lx\"}\n", crc);
    if (!std::fgets(buf.get(), kLineSize, file) || std::strcmp(buf.get(), expected) ||
        std::fgetc(file) != EOF || std::ferror(file)) return false;
    out.swap(rows);
    return true;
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

bool WriteSnapshot(FILE* f, const Shelf& rows) { return Save(f, rows, "shelf"); }
bool WriteSnapshot(FILE* f, const Catalog& rows) { return Save(f, rows, "catalog"); }
bool ReadSnapshot(FILE* f, Shelf& out) {
    if (!Load(f, out, "shelf", kMaxBooks)) return false;
    for (size_t i = 0; i < out.size(); ++i) out[i].shelf_order = i;
    return true;
}
bool ReadSnapshot(FILE* f, Catalog& out) { return Load(f, out, "catalog", kMaxChapters); }
}  // namespace WeRead
