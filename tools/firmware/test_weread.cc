#include "weread_reading.h"
#include <cassert>
#include <cstring>
#include <map>
#include <memory>
#include <unistd.h>

using namespace WeRead;

namespace {
std::map<std::string, std::string> kv;
int scans, polls, refreshes, batches;
bool missing_list, fail_last_batch, offline;

wr_err_t Http(void*, const wr_http_req_t* req, wr_http_on_header_cb, wr_http_on_body_cb body,
              void* ctx, wr_http_resp_t* resp) {
    assert(!offline);
    const std::string url(req->url);
    const std::string payload(req->body ? reinterpret_cast<const char*>(req->body) : "", req->body_len);
    resp->status_code = 200;
    std::string s;
    if (url.find("/wxticket") != std::string::npos) {
        ++scans;
        s = R"({"timeStamp":"1735000000","signature":"test"})";
    } else if (url.find("/sdk/qrconnect") != std::string::npos) {
        s = R"({"errcode":0,"uuid":"unit","qrcode":{"qrcodebase64":"UE5HX1FS"}})";
    } else if (url.find("/l/qrconnect") != std::string::npos) {
        assert(req->timeout_ms >= 60000);
        s = polls++ ? R"({"wx_errcode":405,"wx_code":"test"})" : R"({"wx_errcode":404})";
    } else if (url.find("/login") != std::string::npos) {
        if (payload.find("refreshToken") != std::string::npos) {
            ++refreshes;
            s = R"({"vid":91,"accessToken":"next","refreshToken":"renewed"})";
        } else {
            s = R"({"vid":91,"accessToken":"first","refreshToken":"test","name":"读者"})";
        }
    } else if (url.find("/shelf/sync?") != std::string::npos) {
        s = R"({"bookCount":21,"bookIds":[)";
        for (int i = 0; i <= 20; ++i) s += (i ? ",\"B" : "\"B") + std::to_string(i) + "\"";
        s += "]}";
        if (missing_list) s = "{}";
    } else if (url.find("/shelf/syncbook") != std::string::npos) {
        if (kv["access_token"] == "first") {
            resp->status_code = 401;
            s = R"({"errcode":-2012})";
        } else {
            ++batches;
            const bool last = payload.find("\"B20\"") != std::string::npos;
            if (last && fail_last_batch) return WR_ERR_HTTP;
            s = R"({"books":[)";
            int count = 0;
            for (int i = 0; i <= 20; ++i) {
                std::string id = "\"B" + std::to_string(i) + "\"";
                if (payload.find(id) == std::string::npos) continue;
                if (count++) s += ",";
                s += "{\"bookId\":" + id +
                     R"(,"title":"测试\n书","author":"甲","version":7,"format":"epub","chapterSize":2,)"
                     R"("cover":"https://static.reader.qq.com/cover/1?private=secret"})";
            }
            assert(count == (last ? 1 : 20));
            s += R"(],"bookProgress":[{"bookId":"B0","progress":42}]})";
        }
    } else if (url.find("https://static.reader.qq.com/cover/") == 0) {
        for (size_t i = 0; i < req->header_count; ++i)
            assert(std::strcmp(req->headers[i].name, "accessToken") && std::strcmp(req->headers[i].name, "vid"));
        // Test the cache envelope only. Pixel decoding runs on the actual board.
        s = "\xff\xd8\xff" "stub-image-bytes" "\xff\xd9";
    } else if (url.find("/book/chapterInfos") != std::string::npos) {
        s = missing_list ? R"({"data":[{}]})" :
            R"({"data":[{"bookId":"B0","updated":[{"chapterUid":1,"chapterIdx":1,"title":"第一章"},)"
            R"({"chapterUid":2,"chapterIdx":2,"level":2,"title":"第二章","paid":1}]}]})";
    } else {
        assert(false);
    }
    return body(reinterpret_cast<const uint8_t*>(s.data()), s.size(), ctx) ? WR_OK : WR_ERR_ABORTED;
}

using Client = std::unique_ptr<wr_client_t, decltype(&wr_client_destroy)>;
Client Boot() {
    wr_hal_t h{};
    h.http_request = Http;
    h.now_ms = [](void*) -> int64_t { return 1735000000123LL; };
    h.random_bytes = [](void*, uint8_t* p, size_t n) { std::memset(p, scans + 1, n); };
    h.kv_set = [](void*, const char* k, const char* v) { kv[k] = v; return true; };
    h.kv_get = [](void*, const char* k, char* buf, size_t size) {
        if (!kv.count(k) || kv[k].size() >= size) return false;
        std::strcpy(buf, kv[k].c_str());
        return true;
    };
    h.kv_del = [](void*, const char* k) { kv.erase(k); return true; };
    return {wr_client_create(&h, nullptr), wr_client_destroy};
}
}  // namespace

int main() {
    auto c = Boot();
    assert(c && !wr_client_is_logged_in(c.get()));
    const std::string device = wr_client_device_id(c.get());
    wr_qr_session_t qr{};
    assert(wr_auth_start_qr(c.get(), &qr) == WR_OK && qr.qr_image_len == 6);
    wr_qr_status_t status{};
    char code[64]{};
    assert(wr_auth_poll_qr(c.get(), &qr, &status, code, sizeof(code)) == WR_OK && status == WR_QR_SCANNED);
    assert(wr_auth_poll_qr(c.get(), &qr, &status, code, sizeof(code)) == WR_OK && status == WR_QR_CONFIRMED);
    assert(wr_auth_login(c.get(), code) == WR_OK);
    wr_qr_session_free(c.get(), &qr);
    c.reset();
    c = Boot();
    assert(wr_client_is_logged_in(c.get()) && device == wr_client_device_id(c.get()));
    Shelf books;
    Catalog chapters;
    std::atomic<bool> stop{false};
    assert(FetchShelf(c.get(), stop, books) == WR_OK && books.size() == 21);
    assert(scans == 1 && refreshes == 1 && batches == 2 && kv["refresh_token"] == "renewed");
    assert(books[0].progress == 42 && books[0].cover_key.size() == 32);
    assert(FetchCatalog(c.get(), stop, books[0], chapters) == WR_OK && chapters.size() == 2);
    assert(chapters[1].paid && chapters[1].level == 2);
    std::puts("PASS  QR flow, restored session, single 401 refresh, two batches, chapter list");

    fail_last_batch = true;
    assert(FetchShelf(c.get(), stop, books) == WR_ERR_HTTP && books.size() == 21);
    stop = true;
    assert(FetchShelf(c.get(), stop, books) == WR_ERR_ABORTED && books.size() == 21);
    stop = false;
    missing_list = true;
    assert(FetchShelf(c.get(), stop, books) == WR_ERR_JSON && books.size() == 21);
    assert(FetchCatalog(c.get(), stop, books[0], chapters) == WR_ERR_JSON && chapters.size() == 2);
    std::puts("PASS  interruption, cancellation and invalid envelopes preserve the old data");

    assert(wr_client_set_cache_dir(c.get(), ".") == WR_OK);
    wr_book_t cover{};
    std::strcpy(cover.book_id, books[0].id.c_str());
    std::strcpy(cover.cover, books[0].cover_url.c_str());
    cover.version = books[0].version;
    char key[WR_IMAGE_KEY_LEN]{};
    assert(wr_book_cover(c.get(), &cover, key) == WR_OK && key == books[0].cover_key);

    using File = std::unique_ptr<FILE, decltype(&std::fclose)>;
    File shelf(std::tmpfile(), std::fclose), toc(std::tmpfile(), std::fclose);
    assert(shelf && toc && WriteSnapshot(shelf.get(), books) && WriteSnapshot(toc.get(), chapters));
    std::rewind(shelf.get());
    char data[8192]{};
    size_t len = std::fread(data, 1, sizeof(data) - 1, shelf.get());
    assert(len && std::feof(shelf.get()) && !std::strstr(data, "secret") && !std::strstr(data, "https://"));
    books.clear();
    chapters.clear();
    offline = true;
    c.reset();
    c = Boot();
    assert(wr_client_is_logged_in(c.get()) && scans == 1);
    std::rewind(shelf.get());
    assert(ReadSnapshot(shelf.get(), books) && books.size() == 21 && books[0].title == "测试\n书");
    assert(books[0].format == WR_FORMAT_EPUB);
    assert(books[0].cover_url.empty() && books[0].cover_key.size() == 32);
    auto collect = [](const uint8_t*, size_t n, void* ctx) { *static_cast<size_t*>(ctx) += n; return true; };
    size_t received = 0;
    assert(wr_client_set_cache_dir(c.get(), ".") == WR_OK);
    assert(wr_image_read(c.get(), books[0].cover_key.c_str(), collect, &received) == WR_OK && received > 16);
    wr_session_t session{};
    wr_client_get_session(c.get(), &session);
    std::strcpy(session.vid, "92");
    assert(wr_client_set_session(c.get(), &session) == WR_OK);
    assert(wr_image_read(c.get(), key, collect, &received) == WR_ERR_STORAGE);
    std::puts("PASS  cover cache reuse offline and separation by account");
    std::rewind(toc.get());
    assert(ReadSnapshot(toc.get(), chapters) && chapters[1].uid == 2 && chapters[1].title == "第二章");
    std::rewind(toc.get());
    assert(!ReadSnapshot(toc.get(), books));
    const char* field = std::strstr(data, "B0");
    assert(field && !std::fseek(shelf.get(), field - data, SEEK_SET));
    assert(std::fputc('X', shelf.get()) != EOF);
    std::rewind(shelf.get());
    assert(!ReadSnapshot(shelf.get(), books) && books[0].id == "B0");
    assert(!ftruncate(fileno(toc.get()), 60));
    std::rewind(toc.get());
    assert(!ReadSnapshot(toc.get(), chapters) && chapters.size() == 2);
    // UTF-8 offsets are stable even if a new font changes pagination.
    const auto width = [](uint32_t cp, const void*) { return cp < 128 ? 1 : 2; };
    ChapterText sample{"墨水屏上的风。\nOne two three\n海上升明月。"};
    auto pages = Paginate(sample.text, 6, 2, width, nullptr);
    assert(pages.Pages() > 2 && pages.Page(sample.text, 0) == "墨水屏\n上的");
    assert(pages.PageAt(0) == 0 && pages.PageAt(pages.Start(1) - 1) == 0);
    for (size_t i = 0; i < pages.Pages(); ++i) assert(pages.PageAt(pages.Start(i)) == i);
    auto narrow = Paginate(sample.text, 1, 1, width, nullptr);
    assert(narrow.Page(sample.text, 0) == "墨");
    assert(narrow.PageAt(pages.Start(1)) > 1);
    std::string flat;
    for (size_t i = 0; i < pages.Pages(); ++i) {
        for (char ch : pages.Page(sample.text, i)) if (ch != '\n') flat += ch;
    }
    assert(flat == "墨水屏上的风。One two three海上升明月。");
    const std::string words = "We read";
    assert(Paginate(words, 5, 1, width, nullptr).Page(words, 0) == "We ");
    File body(std::tmpfile(), std::fclose), mark(std::tmpfile(), std::fclose);
    Position saved{42, pages.Start(1)}, loaded;
    assert(body && mark && WriteSnapshot(body.get(), sample) && WriteSnapshot(mark.get(), saved));
    std::rewind(body.get());
    std::rewind(mark.get());
    ChapterText text;
    assert(ReadSnapshot(body.get(), text) && text.text == sample.text);
    assert(ReadSnapshot(mark.get(), loaded) && loaded.uid == 42 && loaded.offset == pages.Start(1));
    assert(!std::fseek(body.get(), 13, SEEK_SET) && std::fputc('x', body.get()) != EOF);
    std::rewind(body.get());
    assert(!ReadSnapshot(body.get(), text) && text.text == sample.text);
    assert(!ftruncate(fileno(mark.get()), 14));
    std::rewind(mark.get());
    assert(!ReadSnapshot(mark.get(), loaded));
    assert(!WriteSnapshot(mark.get(), Position{-1, 0}));
    assert(!WriteSnapshot(body.get(), ChapterText{"\xf4\x90\x80\x80"}));
    assert(!WriteSnapshot(body.get(), ChapterText{std::string(kMaxTextBytes + 1, 'a')}));
    assert(!WriteSnapshot(body.get(), ChapterText{" \n\t"}));
    stop = true;
    assert(FetchText(c.get(), stop, books[0], 1, text) == WR_ERR_ABORTED && text.text == sample.text);
    stop = false;
    std::puts("PASS  pagination, UTF-8, offsets, bounded cache, CRC, truncation and cancellation");
    wr_client_logout_local(c.get());
    c.reset();
    c = Boot();
    assert(!wr_client_is_logged_in(c.get()) && !kv.count("refresh_token") && !kv.count("access_token"));
    std::puts("PASS  offline snapshots, no signed URLs, schema, CRC, truncation and logout");
}
