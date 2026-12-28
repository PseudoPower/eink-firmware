#pragma once
#include <atomic>
#include <cstdio>
#include <string>
#include <vector>
#include <weread/weread.h>

namespace WeRead {
struct Book {
    std::string id, title, author;
    std::string cover_key;  // Opaque, no signed URLs on disk
    std::string cover_url;  // Only present after an online refresh
    int version = 0;
    int chapters = 0;
    int progress = 0;
    wr_book_format_t format = WR_FORMAT_UNKNOWN;
    int cloud_uid = 0, cloud_index = 0, cloud_offset = 0;
    int64_t cloud_updated = 0;
    size_t shelf_order = 0;  // Original server order in shelf.jsonl (transient, not serialized)
};

struct Chapter {
    std::string title;
    std::string tar;  // Only present after an online catalog refresh, never written to disk
    int uid = 0;
    int index = 0;
    int level = 0;
    bool paid = false;
};

using Shelf = std::vector<Book>;
using Catalog = std::vector<Chapter>;

void FillWrBook(const Book& book, wr_book_t& out);
void FillWrChapter(const Chapter& ch, wr_chapter_t& out);

// Never publish partial responses. Each call starts from a zero sync key.
wr_err_t FetchShelf(wr_client_t* client, const std::atomic<bool>& stop, Shelf& out);
wr_err_t FetchCatalog(wr_client_t* client, const std::atomic<bool>& stop, const Book& book, Catalog& out);

// JSON Lines with a versioned header, bounded entries and a CRC trailer.
// The caller owns the SD transaction, file handle and final replacement.
bool WriteSnapshot(FILE* file, const Shelf& rows);
bool WriteSnapshot(FILE* file, const Catalog& rows);
bool ReadSnapshot(FILE* file, Shelf& out);
bool ReadSnapshot(FILE* file, Catalog& out);
}  // namespace WeRead
