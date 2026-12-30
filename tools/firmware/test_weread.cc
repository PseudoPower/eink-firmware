#include "weread_reading.h"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <unistd.h>
#include <vector>
#include <zlib.h>

using namespace WeRead;

namespace {
std::map<std::string, std::string> kv;
int scans, polls, refreshes, batches, feature_calls, upload_calls;
bool missing_list, fail_last_batch, offline;
std::vector<std::string> progress_replies;

const char* Header(const wr_http_req_t* req, const char* name) {
    for (size_t i = 0; i < req->header_count; ++i)
        if (!std::strcmp(req->headers[i].name, name)) return req->headers[i].value;
    return nullptr;
}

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
        assert(Header(req, "appver") && !std::strcmp(Header(req, "appver"), "2.1.2.10245900"));
        assert(Header(req, "basever") && !std::strcmp(Header(req, "basever"), "2.1.2.10245900"));
        if (payload.find("refreshToken") != std::string::npos) {
            ++refreshes;
            s = R"({"vid":91,"accessToken":"next","refreshToken":"renewed"})";
        } else {
            s = R"({"vid":91,"accessToken":"first","refreshToken":"test","name":"读者"})";
        }
    } else if (url.find("/shelf/sync?") != std::string::npos) {
        assert(Header(req, "appver") && !std::strcmp(Header(req, "appver"), "8.3.0.10164151"));
        assert(Header(req, "basever") && !std::strcmp(Header(req, "basever"), "2.1.2.10245900"));
        s = R"({"bookCount":22,"bookIds":[{"bookId":"B0","type":0},{"bookId":"L999","type":1})";
        for (int i = 1; i < 20; ++i) s += ",\"B" + std::to_string(i) + "\"";
        s += R"(,{"bookId":"CB_20","type":0}]})";
        if (missing_list) s = "{}";
    } else if (url.find("/shelf/syncbook") != std::string::npos) {
        assert(Header(req, "appver") && !std::strcmp(Header(req, "appver"), "2.1.2.10245900"));
        assert(payload.find("L999") == std::string::npos);
        if (kv["access_token"] == "first") {
            resp->status_code = 401;
            s = R"({"errcode":-2012})";
        } else {
            ++batches;
            const bool last = payload.find("\"CB_20\"") != std::string::npos;
            if (last && fail_last_batch) return WR_ERR_HTTP;
            s = R"({"books":[)";
            int count = 0;
            for (int i = 0; i < 20; ++i) {
                std::string id = "\"B" + std::to_string(i) + "\"";
                if (payload.find(id) == std::string::npos) continue;
                if (count++) s += ",";
                s += "{\"bookId\":" + id +
                     R"(,"title":"测试\n书","author":"甲","version":7,"format":"epub","chapterSize":2,)"
                     R"("cover":"https://static.reader.qq.com/cover/1?private=secret"})";
            }
            if (payload.find("\"CB_20\"") != std::string::npos) {
                if (count++) s += ",";
                s += R"({"bookId":"CB_20","title":"自传文本","author":"","version":0,"format":"txt","chapterSize":null,)"
                     R"("cover":"https://weread-1258476243.file.myqcloud.com/app/assets/bookcover/book_cover_default_imported_eink.png"})";
            }
            assert(count == (last ? 1 : 20));
            s += R"(],"bookProgress":[{"bookId":"B0","progress":42,"updateTime":1735000900}]})";
        }
    } else if (url.find("/feature?synckey=0") != std::string::npos) {
        ++feature_calls;
        s = R"({"feature":{"guest_token":"tok_test_123"}})";
    } else if (url.find("/book/getProgress?bookId=B0") != std::string::npos) {
        assert(!progress_replies.empty());
        s = progress_replies.front();
        progress_replies.erase(progress_replies.begin());
        if (s.empty()) return WR_ERR_HTTP;
    } else if (url.find("/book/read") != std::string::npos) {
        assert(req->method == WR_HTTP_POST);
        assert(payload.find(R"("bookId":"B0")") != std::string::npos);
        assert(payload.find(R"("chapterUid":2)") != std::string::npos);
        assert(payload.find(R"("chapterIdx":2)") != std::string::npos);
        assert(payload.find(R"("chapterOffset":128)") != std::string::npos);
        assert(payload.find(R"("readingTime":45)") != std::string::npos);
        assert(payload.find(R"("summary":"测试摘要")") != std::string::npos);
        assert(payload.find(R"("novalTime":)") != std::string::npos);
        assert(payload.find(R"("signature":")") != std::string::npos);
        ++upload_calls;
        s = R"({"succ":1,"synckey":1735000010})";
    } else if (url.find("https://static.reader.qq.com/cover/") == 0 ||
               url.find("https://weread-1258476243.file.myqcloud.com/") == 0) {
        for (size_t i = 0; i < req->header_count; ++i)
            assert(std::strcmp(req->headers[i].name, "accessToken") && std::strcmp(req->headers[i].name, "vid"));
        // Test the cache envelope only. Pixel decoding runs on the actual board.
        s = "\xff\xd8\xff" "stub-image-bytes" "\xff\xd9";
    } else if (url.find("/book/chapterInfos") != std::string::npos) {
        s = missing_list ? R"({"data":[{}]})" :
            R"({"data":[{"bookId":"B0","updated":[{"chapterUid":1,"chapterIdx":1,"title":"第一章","tar":"https://res.weread.qq.com/wrco/secret.tar"},)"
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
    assert(books[0].progress == 42 && books[0].cloud_updated == 1735000900 && books[0].cover_key.size() == 32);
    assert(books[0].shelf_order == 0 && books[20].shelf_order == 20);
    assert(books[20].id == "CB_20" && books[20].format == WR_FORMAT_TXT && books[20].version == 0 &&
           books[20].chapters == 0 && books[20].author.empty() && books[20].cover_key.size() == 32);
    assert(FetchCatalog(c.get(), stop, books[0], chapters) == WR_OK && chapters.size() == 2);
    assert(chapters[0].tar == "https://res.weread.qq.com/wrco/secret.tar");
    assert(chapters[1].paid && chapters[1].level == 2);

    wr_progress_update_t upd{};
    upd.book_version = 7;
    upd.chapter_uid = 2;
    upd.chapter_idx = 2;
    upd.chapter_offset = 128;
    upd.chapter_progress = 60;
    upd.progress = 55;
    upd.reading_time = 45;
    upd.summary = "测试摘要";
    upd.timezone = "+08:00";
    assert(wr_book_update_progress(c.get(), "B0", &upd) == WR_OK);
    assert(feature_calls == 1 && upload_calls == 1 && kv["guest_token"] == "tok_test_123");
    assert(wr_book_update_progress(c.get(), "B0", &upd) == WR_OK);
    assert(feature_calls == 1 && upload_calls == 2);
    std::puts("PASS  QR flow, restored session, single 401 refresh, two batches, chapter list, progress upload");

    {
        SyncRecord r{{2, 384, 2, 5, 3, 10, 42, 1735000020}, 128, 2, 60, 55, 45, true};
        const std::string empty = R"({"book":null})";
        const std::string old = R"({"book":{"chapterUid":2,"chapterIdx":2,"chapterOffset":100,"updateTime":10}})";
        const std::string moved = R"({"book":{"chapterUid":2,"chapterIdx":2,"chapterOffset":105,"updateTime":10}})";
        const std::string target = R"({"book":{"chapterUid":2,"chapterIdx":2,"chapterOffset":128,"updateTime":11}})";
        const std::string zero = R"({"book":{"chapterUid":3,"progress":0}})";
        wr_progress_t observed{};
        auto attempt = [&](std::vector<std::string> replies, bool current = true) {
            progress_replies = std::move(replies);
            wr_err_t rc;
            auto result = SyncOnce(c.get(), books[0], r, "+08:00", "测试摘要", [=] { return current; }, observed, rc);
            assert(progress_replies.empty());
            return result;
        };
        const int before = upload_calls;
        assert(attempt({empty}) == SyncOutcome::Conflict);  // shelf hints disagree
        const auto saved_percent = books[0].progress;
        books[0].progress = 0;
        assert(attempt({""}) == SyncOutcome::Retry);
        assert(attempt({zero}) == SyncOutcome::Conflict);
        assert(attempt({old}) == SyncOutcome::Conflict);
        r.base = observed;
        r.known = true;
        assert(attempt({empty}) == SyncOutcome::Conflict);
        assert(attempt({moved}) == SyncOutcome::Conflict);
        SyncRecord disk = r;
        assert(Reconcile(disk, r, SyncOutcome::Conflict, observed) && disk.pending && disk.blocked);
        assert(attempt({old}, false) == SyncOutcome::Stale);
        assert(upload_calls == before);
        assert(attempt({old, ""}) == SyncOutcome::Unverified);
        assert(attempt({old, moved}) == SyncOutcome::Unverified);
        assert(!Reconcile(disk, r, SyncOutcome::Unverified, observed) && disk.pending);
        assert(attempt({target}) == SyncOutcome::Confirmed && upload_calls == before + 2);
        assert(attempt({old, target}) == SyncOutcome::Confirmed);
        disk = r;
        ++disk.local.sequence;
        disk.local.offset += 3;
        ++disk.units;
        assert(Reconcile(disk, r, SyncOutcome::Confirmed, observed) && disk.pending && !disk.blocked);
        assert(SameProgress(disk.base, observed));
        assert(!Reconcile(disk, r, SyncOutcome::Confirmed, observed));
        r.known = false;
        r.base = {};
        assert(attempt({empty, target}) == SyncOutcome::Confirmed);
        disk = r;
        assert(Reconcile(disk, r, SyncOutcome::Confirmed, observed) && !disk.pending && disk.known);
        disk.pending = disk.blocked = true;
        disk.base.updated = 1735000912345LL;
        std::unique_ptr<FILE, decltype(&std::fclose)> queue(std::tmpfile(), std::fclose);
        assert(queue && WriteSnapshot(queue.get(), disk));
        std::rewind(queue.get());
        SyncRecord restored;
        assert(ReadSnapshot(queue.get(), restored) && restored.pending && restored.blocked && restored.known);
        assert(SameAnchor(restored.local, disk.local) && SameProgress(restored.base, disk.base));
        assert(restored.local.updated == r.local.updated && restored.units == 128);
        std::rewind(queue.get());
        std::fputc(0, queue.get());
        std::rewind(queue.get());
        assert(!ReadSnapshot(queue.get(), restored));
        // Persist an unsent turn, discard both the client and RAM state,
        // then interrupt the readback. A second cold boot must not POST again.
        auto cold_boot = [&] {
            std::rewind(queue.get());
            assert(WriteSnapshot(queue.get(), r));
            r = {};
            c.reset();
            c = Boot();
            std::rewind(queue.get());
            assert(wr_client_is_logged_in(c.get()) && ReadSnapshot(queue.get(), r));
        };
        int sent_count = upload_calls;
        cold_boot();
        assert(r.pending && !r.known && !r.blocked);
        const auto failed = attempt({empty, ""});
        assert(failed == SyncOutcome::Unverified && upload_calls == sent_count + 1);
        assert(!Reconcile(r, r, failed, observed) && r.pending);
        cold_boot();
        const auto confirmed = attempt({target});
        assert(confirmed == SyncOutcome::Confirmed && upload_calls == sent_count + 1);
        disk = r;
        assert(Reconcile(disk, r, confirmed, observed));
        r = disk;
        cold_boot();
        assert(!r.pending && r.known && AtTarget(r, r.base));
        std::puts("PASS  cold restart, reconnect, lost readback, exactly one POST and durable confirmation");
        books[0].progress = saved_percent;
        std::puts("PASS  durable queue, conflict, stale task, offline, readback and in-flight turns");
    }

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
    wr_book_t imported_cover{};
    FillWrBook(books[20], imported_cover);
    char imported_key[WR_IMAGE_KEY_LEN]{};
    assert(wr_book_cover(c.get(), &imported_cover, imported_key) == WR_OK && imported_key == books[20].cover_key);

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
    assert(chapters[0].tar.empty());  // Signed/remote tar URLs are never persisted to snapshots.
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
    // Paragraph gap, first-line indent (avoiding double indent), and Unicode normalization.
    std::string dirty = "\xef\xbb\xbf甲\xe2\x80\x8b乙\xe2\x80\x83丙\xc2\xa0丁\xe2\x80\x91戊\xe2\x80\xa8\r\n\n己\xef\xb8\x8f";
    NormalizeText(dirty);
    assert(dirty == "甲乙\xe3\x80\x80丙 丁-戊\n己");
    LayoutConfig rich{12, 40, 10, 2, 8, 4, 0, true, 0};
    std::string two_paras = "第一段测试文字很长需要折行。\n\xe3\x80\x80\xe3\x80\x80第二段已有缩进。\n第三段无缩进。";
    auto styled = Paginate(two_paras, rich, width, nullptr);
    assert(styled.Pages() >= 2);
    assert(styled.lines[0].para_start && styled.lines[0].x == 4 && styled.lines[0].y == 0 && styled.lines[0].wrapped);
    assert(!styled.lines[1].para_start && styled.lines[1].x == 0 && styled.lines[1].y == 12);
    bool saw_preindented = false, saw_autoindented = false;
    for (const auto& ln : styled.lines) {
        const std::string piece(two_paras, ln.offset, ln.length);
        if (piece.find("第二段") != std::string::npos) saw_preindented = ln.para_start && ln.x == 0;
        if (piece.find("第三段") != std::string::npos) saw_autoindented = ln.para_start && ln.x == 4;
    }
    assert(saw_preindented && saw_autoindented);
    for (size_t i = 0; i < styled.Pages(); ++i) assert(styled.PageAt(styled.Start(i)) == i);

    // Image header probing (PNG IHDR & JPEG SOF0) and rich chapter layout (headings, images, footnotes).
    const uint8_t png_hdr[24] = {137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R',
                                 0, 0, 0x01, 0x90, 0, 0, 0x00, 0xc8};  // 400 x 200
    const uint8_t jpg_hdr[16] = {0xff, 0xd8, 0xff, 0xe0, 0, 4, 0, 0, 0xff, 0xc0, 0, 7, 8, 0x01, 0x2c, 0x02};
    uint8_t jpg_valid[17] = {0xff, 0xd8, 0xff, 0xe0, 0, 4, 0, 0, 0xff, 0xc0, 0, 7, 8, 0x01, 0x2c, 0x02, 0x58};  // 600 x 300
    int iw = 0, ih = 0;
    assert(ParseImageDimensions(png_hdr, sizeof(png_hdr), iw, ih) && iw == 400 && ih == 200);
    assert(!ParseImageDimensions(jpg_hdr, sizeof(jpg_hdr), iw, ih));
    assert(ParseImageDimensions(jpg_valid, sizeof(jpg_valid), iw, ih) && iw == 600 && ih == 300);

    ChapterText rich_ch;
    rich_ch.text = "卷首标题\n正文第一段[注1]。\n正文第二段。";
    rich_ch.headings.push_back({0, 12, 1});
    const uint32_t fn_pos = static_cast<uint32_t>(rich_ch.text.find("[注1]"));
    rich_ch.footnotes.push_back({fn_pos, "这是注释内容"});
    const uint32_t img_pos = static_cast<uint32_t>(rich_ch.text.find("正文第二段"));
    rich_ch.images.push_back({img_pos, "i1-0.png", "示例图", ImageOrigin::Offline, false, 400, 200});
    rich_ch.rich = true;
    LayoutConfig rich_cfg{40, 60, 10, 2, 6, 4, 0, true, 30};
    auto rich_pages = Paginate(rich_ch, rich_cfg, width, nullptr);
    assert(rich_pages.Pages() >= 2);
    assert(rich_pages.lines[0].heading && rich_pages.lines[0].x == 0);
    bool saw_image_block = false, saw_footnote = false;
    for (size_t p = 0; p < rich_pages.Pages(); ++p) {
        for (size_t li = rich_pages.PageBegin(p); li < rich_pages.PageEnd(p); ++li) {
            if (rich_pages.lines[li].image_index == 0) {
                saw_image_block = true;
                assert(rich_pages.lines[li].draw_w <= 40 && rich_pages.lines[li].draw_h <= 30);
            }
        }
        auto notes = rich_pages.PageFootnotes(rich_ch, p);
        if (!notes.empty()) {
            assert(notes.size() == 1 && notes[0] == 0);
            saw_footnote = true;
        }
    }
    assert(saw_image_block && saw_footnote);
    rich_cfg.show_images = false;
    auto no_img_pages = Paginate(rich_ch, rich_cfg, width, nullptr);
    for (const auto& ln : no_img_pages.lines) assert(ln.image_index < 0);

    // Real libweread ZIP32 STORE (.wrc and .epub) round-trip with heading, footnote and PNG illustration.
    {
        auto put16 = [](std::vector<uint8_t>& v, uint16_t x) {
            v.push_back(uint8_t(x)); v.push_back(uint8_t(x >> 8));
        };
        auto put32 = [&](std::vector<uint8_t>& v, uint32_t x) {
            put16(v, uint16_t(x)); put16(v, uint16_t(x >> 16));
        };
        auto make_zip = [&](const std::vector<std::pair<std::string, std::vector<uint8_t>>>& entries) {
            std::vector<uint8_t> out, cd;
            for (const auto& [name, data] : entries) {
                const uint32_t off = uint32_t(out.size());
                const uint32_t crc = uint32_t(crc32(0, data.data(), uInt(data.size())));
                put32(out, 0x04034b50); put16(out, 20); put16(out, 0); put16(out, 0); put16(out, 0); put16(out, 33);
                put32(out, crc); put32(out, uint32_t(data.size())); put32(out, uint32_t(data.size()));
                put16(out, uint16_t(name.size())); put16(out, 0);
                out.insert(out.end(), name.begin(), name.end());
                out.insert(out.end(), data.begin(), data.end());
                put32(cd, 0x02014b50); put16(cd, 20); put16(cd, 20); put16(cd, 0); put16(cd, 0); put16(cd, 0); put16(cd, 33);
                put32(cd, crc); put32(cd, uint32_t(data.size())); put32(cd, uint32_t(data.size()));
                put16(cd, uint16_t(name.size())); put16(cd, 0); put16(cd, 0); put16(cd, 0); put16(cd, 0); put32(cd, 0);
                put32(cd, off);
                cd.insert(cd.end(), name.begin(), name.end());
            }
            const uint32_t cd_off = uint32_t(out.size());
            out.insert(out.end(), cd.begin(), cd.end());
            put32(out, 0x06054b50); put16(out, 0); put16(out, 0);
            put16(out, uint16_t(entries.size())); put16(out, uint16_t(entries.size()));
            put32(out, uint32_t(cd.size())); put32(out, cd_off); put16(out, 0);
            return out;
        };
        // Minimal valid 1x1 grayscale PNG (67 bytes, valid signature + IHDR + IDAT + IEND).
        const std::vector<uint8_t> png = {
            0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 'I', 'H', 'D', 'R',
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x3a, 0x7e, 0x9b, 0x55,
            0x00, 0x00, 0x00, 0x0a, 'I', 'D', 'A', 'T', 0x78, 0x9c, 0x63, 0x60, 0x00, 0x00, 0x00, 0x02, 0x00, 0x01,
            0xe5, 0x27, 0xde, 0xfc, 0x00, 0x00, 0x00, 0x00, 'I', 'E', 'N', 'D', 0xae, 0x42, 0x60, 0x82
        };
        const std::string xhtml =
            "<html><body><h1>第一章 渡口</h1>"
            "<p>第一段正文<img class=\"qqreader-footnote\" alt=\"河岸注释说明\"/>继续。</p>"
            "<figure><img class=\"figure\" src=\"images/i1-0.png\" alt=\"渡船插图\"/></figure>"
            "<p>第二段正文。</p></body></html>";
        const auto zip_bytes = make_zip({
            {"OEBPS/c1.xhtml", {xhtml.begin(), xhtml.end()}},
            {"OEBPS/images/i1-0.png", png},
        });
        wr_book_t wb{};
        FillWrBook(books[0], wb);
        char wrc_path[256] = {};
        assert(wr_offline_path(c.get(), &wb, 1, wrc_path, sizeof(wrc_path)) == WR_OK);
        assert(std::strstr(wrc_path, "/books/B0/v7/chapters/0/1.wrc") != nullptr);
        std::filesystem::create_directories(std::filesystem::path(wrc_path).parent_path());
        {
            File wf(std::fopen(wrc_path, "wb"), std::fclose);
            assert(wf && std::fwrite(zip_bytes.data(), 1, zip_bytes.size(), wf.get()) == zip_bytes.size());
        }
        ChapterText wrc_ch;
        assert(ReadOfflineChapter(c.get(), stop, books[0], 1, wrc_ch) == WR_OK);
        assert(wrc_ch.rich && wrc_ch.headings.size() == 1 && wrc_ch.footnotes.size() == 1 && wrc_ch.images.size() == 1);
        assert(wrc_ch.footnotes[0].note == "河岸注释说明");
        assert(wrc_ch.text.find("[注1]") != std::string::npos);
        assert(wrc_ch.images[0].origin == ImageOrigin::Offline && wrc_ch.images[0].key == "i1-0.png");
        size_t img_bytes = 0;
        assert(wr_offline_read_image(c.get(), &wb, 1, wrc_ch.images[0].key.c_str(), collect, &img_bytes) == WR_OK);
        assert(img_bytes == png.size());

        char epub_path[256] = {};
        assert(wr_epub_path(c.get(), &wb, epub_path, sizeof(epub_path)) == WR_OK);
        assert(std::strstr(epub_path, "/books/B0/v7/book.epub") != nullptr);
        std::filesystem::create_directories(std::filesystem::path(epub_path).parent_path());
        {
            File ef(std::fopen(epub_path, "wb"), std::fclose);
            assert(ef && std::fwrite(zip_bytes.data(), 1, zip_bytes.size(), ef.get()) == zip_bytes.size());
        }
        ChapterText epub_ch;
        assert(ReadLocalEpubChapter(c.get(), stop, books[0], 1, epub_ch) == WR_OK);
        assert(epub_ch.rich && epub_ch.headings.size() == 1 && epub_ch.footnotes.size() == 1 && epub_ch.images.size() == 1);
        assert(epub_ch.images[0].origin == ImageOrigin::Epub && epub_ch.images[0].key == "i1-0.png");
        img_bytes = 0;
        assert(wr_epub_read_image(c.get(), &wb, epub_ch.images[0].key.c_str(), collect, &img_bytes) == WR_OK);
        assert(img_bytes == png.size());

        // WRT1 remains readable without a completion index. Online fallback
        // and .bak files must never be counted as full offline downloads.
        auto bucket = std::filesystem::path(wrc_path).parent_path();
        const auto wrt = (bucket / "1.wrt").string();
        auto write_text = [](const std::string& path, const ChapterText& text) {
            File f(std::fopen(path.c_str(), "wb"), std::fclose);
            assert(f && WriteSnapshot(f.get(), text));
        };
        ChapterText preview("试读");
        write_text(wrt, preview);
        assert(!VerifiedWrt(wrt, 1) && !ConfirmWrt(wrt, 1, wrc_ch));
        write_text(wrt, wrc_ch);
        assert(ConfirmWrt(wrt, 1, wrc_ch) && VerifiedWrt(wrt, 1));
        assert(!VerifiedWrt(wrt, 257) && !HasWrtReceipt(wrt, 257));
        std::filesystem::remove(wrt);
        assert(HasWrtReceipt(wrt, 1) && !VerifiedWrt(wrt, 1));
        write_text(wrt, wrc_ch);
        const auto last = (bucket / "255.wrt").string();
        write_text(last, epub_ch);
        assert(ConfirmWrt(last, 255, epub_ch) && VerifiedWrt(last, 255) && VerifiedWrt(wrt, 1));
        std::filesystem::copy_file(wrt, wrt + ".bak");
        write_text(wrt, preview);
        assert(!VerifiedWrt(wrt, 1));
        std::filesystem::resize_file(last, 13);
        assert(!VerifiedWrt(last, 255));
        write_text(wrt, wrc_ch);
        assert(VerifiedWrt(wrt, 1));
        std::filesystem::resize_file(bucket / "wrt.idx", 17);
        assert(!VerifiedWrt(wrt, 1));
        assert(ConfirmWrt(wrt, 1, wrc_ch) && VerifiedWrt(wrt, 1));
        std::puts("PASS  offline WRT readback, preview rejection, UID isolation and interrupted index");

        // Verify v2 scan & cache deletion preserve toc/meta/progress.
        wr_store_book_stats_t stats{};
        assert(wr_store_scan_book(c.get(), &wb, &stats, nullptr, nullptr) == WR_OK);
        assert(stats.epub_ready && stats.wrc_count == 1 && stats.total_bytes >= zip_bytes.size() * 2);
        assert(wr_store_delete_book_cache(c.get(), &wb) == WR_OK);
        assert(!std::filesystem::exists(wrc_path) && !std::filesystem::exists(epub_path));
        assert(!std::filesystem::exists(wrt) && !std::filesystem::exists(bucket / "wrt.idx"));
        std::puts("PASS  rich chapter elements, headings, footnotes, .wrc and .epub local reading (v2 layout)");
    }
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
    std::rewind(mark.get());
    Position extended{57, 21, 2, 3, 4, 5, 8};
    assert(WriteSnapshot(mark.get(), extended));
    std::rewind(mark.get());
    assert(ReadSnapshot(mark.get(), loaded) && loaded.uid == 57 && loaded.offset == 21);
    assert(loaded.chapter == 2 && loaded.chapters == 3 && loaded.page == 4 && loaded.pages == 5 &&
           loaded.sequence == 8 && loaded.updated == 0);
    assert(!std::fseek(mark.get(), 20, SEEK_SET) && std::fputc(3, mark.get()) != EOF);
    std::rewind(mark.get());
    assert(!ReadSnapshot(mark.get(), loaded) && loaded.page == 4);
    extended.page = 6;
    assert(!WriteSnapshot(mark.get(), extended));

    // WRP3 with 64-bit Unix timestamp + CRC + truncation validation.
    {
        File mark3(std::tmpfile(), std::fclose);
        Position wrp3{57, 21, 2, 3, 4, 5, 8, 1735000999LL};
        Position out3{};
        assert(mark3 && WriteSnapshot(mark3.get(), wrp3));
        std::rewind(mark3.get());
        assert(ReadSnapshot(mark3.get(), out3));
        assert(out3.uid == 57 && out3.offset == 21 && out3.chapter == 2 && out3.chapters == 3 &&
               out3.page == 4 && out3.pages == 5 && out3.sequence == 8 && out3.updated == 1735000999LL);
        // Corrupt a byte inside the timestamp payload and verify CRC rejects it.
        assert(!std::fseek(mark3.get(), 32, SEEK_SET) && std::fputc(0x55, mark3.get()) != EOF);
        std::rewind(mark3.get());
        assert(!ReadSnapshot(mark3.get(), out3) && out3.updated == 1735000999LL);
        // Truncate WRP3 file and verify rejection.
        assert(!ftruncate(fileno(mark3.get()), 40));
        std::rewind(mark3.get());
        assert(!ReadSnapshot(mark3.get(), out3));
    }

    // Recency sorting and restoring default server order (with aligned positions).
    {
        assert(NormalizeTimestampSec(1735000123456LL) == 1735000123LL);
        assert(NormalizeTimestampSec(1735000123LL) == 1735000123LL);
        assert(NormalizeTimestampSec(-10) == 0);

        Shelf s(5);
        std::vector<Position> p(5);
        for (size_t i = 0; i < 5; ++i) {
            s[i].id = "S" + std::to_string(i);
            s[i].shelf_order = i;
        }
        // S1: cloud newer (in ms) than local
        s[1].cloud_updated = 1735000200000LL;
        p[1] = {11, 10, 1, 10, 1, 5, 2, 1735000100LL};
        // S2: local newer than cloud (newest overall)
        s[2].cloud_updated = 1735000150LL;
        p[2] = {22, 20, 2, 10, 2, 5, 3, 1735000500LL};
        // S3: legacy WRP2 local position without timestamp (sequence tie-break)
        p[3] = {33, 30, 3, 10, 3, 5, 9, 0};

        SortShelfByRecency(s, p);
        assert(s[0].id == "S2" && p[0].uid == 22);
        assert(s[1].id == "S1" && p[1].uid == 11);
        assert(s[2].id == "S3" && p[2].uid == 33);
        assert(s[3].id == "S0" && p[3].uid == -1);
        assert(s[4].id == "S4" && p[4].uid == -1);

        SortShelfByDefaultOrder(s, p);
        for (size_t i = 0; i < 5; ++i) assert(s[i].id == "S" + std::to_string(i));
        assert(p[0].uid == -1 && p[1].uid == 11 && p[2].uid == 22 && p[3].uid == 33 && p[4].uid == -1);

        // CloudIsNewerThanLocal & ShelfCloudHint: two-way sync decision matrix.
        Book b_hint{};
        b_hint.cloud_uid = 20;
        b_hint.cloud_index = 5;
        b_hint.cloud_offset = 300;
        b_hint.progress = 48;
        b_hint.cloud_updated = 1735000800LL;
        const wr_progress_t hint = ShelfCloudHint(b_hint);
        assert(hint.present && hint.chapter_uid == 20 && hint.chapter_idx == 5 &&
               hint.chapter_offset == 300 && hint.percent == 48 && hint.updated == 1735000800LL);
        // 1) No local position -> adopt cloud
        assert(CloudIsNewerThanLocal(hint, Position{}, -1));
        // 2) Same chapter & exact same offset -> do not adopt
        assert(!CloudIsNewerThanLocal(hint, Position{20, 100, 5, 10, 1, 5, 1, 1735000700LL}, 300));
        // 3) WRP3 timestamped: phone newer (different chapter or different offset) -> adopt
        assert(CloudIsNewerThanLocal(hint, Position{18, 50, 3, 10, 1, 5, 1, 1735000700LL}, 50));
        assert(CloudIsNewerThanLocal(hint, Position{20, 50, 5, 10, 1, 5, 1, 1735000700LL}, 120));
        // 4) WRP3 timestamped: local newer than phone -> do NOT adopt older phone position
        assert(!CloudIsNewerThanLocal(hint, Position{18, 50, 3, 10, 1, 5, 1, 1735000900LL}, 50));
        // 5) Legacy WRP2 (updated == 0): phone ahead by chapter or offset -> adopt; phone behind -> keep local
        assert(CloudIsNewerThanLocal(hint, Position{18, 50, 3, 10, 1, 5, 1, 0}, 50));
        assert(CloudIsNewerThanLocal(hint, Position{20, 50, 5, 10, 1, 5, 1, 0}, 120));
        assert(!CloudIsNewerThanLocal(hint, Position{25, 50, 8, 10, 1, 5, 1, 0}, 50));
        assert(!CloudIsNewerThanLocal(hint, Position{20, 50, 5, 10, 1, 5, 1, 0}, 450));
        // 6) Absent cloud progress -> never adopt
        assert(!CloudIsNewerThanLocal(wr_progress_t{}, Position{}, -1));
        std::puts("PASS  WRP3 timestamp persistence, recency sort, default order and cloud-vs-local sync rules");
    }

    // Legacy directory migration (/sdcard/metalio/e-ink/settings/system/weread -> /sdcard/weread).
    {
        namespace fs = std::filesystem;
        const fs::path base = fs::temp_directory_path() / ("weread-mig-" + std::to_string(getpid()));
        fs::remove_all(base);
        const fs::path legacy = base / "metalio/e-ink/settings/system/weread";
        const fs::path target = base / "weread";
        // 1) Missing legacy dir is a no-op returning true.
        assert(MigrateWeReadDirectory(legacy.string(), target.string()));
        assert(!fs::exists(target));
        // 2) Clean rename when target does not exist yet.
        fs::create_directories(legacy / "acc1");
        {
            File f(std::fopen((legacy / "acc1/shelf.jsonl").c_str(), "wb"), std::fclose);
            assert(f && std::fwrite("old-shelf", 1, 9, f.get()) == 9);
        }
        assert(MigrateWeReadDirectory(legacy.string(), target.string()));
        assert(!fs::exists(legacy) && fs::exists(target / "acc1/shelf.jsonl"));
        // 3) Recursive merge when both legacy and target exist: keep existing target files, move missing ones.
        fs::create_directories(legacy / "acc1");
        fs::create_directories(legacy / "acc2");
        {
            File f1(std::fopen((legacy / "acc1/shelf.jsonl").c_str(), "wb"), std::fclose);
            File f2(std::fopen((legacy / "acc1/extra.wrc").c_str(), "wb"), std::fclose);
            File f3(std::fopen((legacy / "acc2/pos.wrp").c_str(), "wb"), std::fclose);
            assert(f1 && std::fwrite("legacy-dup", 1, 10, f1.get()) == 10);
            assert(f2 && std::fwrite("wrc-data", 1, 8, f2.get()) == 8);
            assert(f3 && std::fwrite("wrp-data", 1, 8, f3.get()) == 8);
        }
        assert(MigrateWeReadDirectory(legacy.string(), target.string()));
        assert(!fs::exists(legacy));
        assert(fs::exists(target / "acc1/extra.wrc") && fs::exists(target / "acc2/pos.wrp"));
        {
            File f(std::fopen((target / "acc1/shelf.jsonl").c_str(), "rb"), std::fclose);
            char buf[32]{};
            assert(f && std::fread(buf, 1, sizeof(buf), f.get()) == 9 && std::string(buf, 9) == "old-shelf");
        }
        fs::create_directories(legacy / "acc2");
        for (const char* n : {"pos.wrp", "pos.wrq", "pos.wrp.bak", "pos.wrq.bak"}) {
            File a(std::fopen((legacy / "acc2" / n).c_str(), "wb"), std::fclose);
            File b(std::fopen((target / "acc2" / n).c_str(), "wb"), std::fclose);
            assert(a && b && std::fputs("old", a.get()) >= 0 && std::fputs("current", b.get()) >= 0);
        }
        assert(!MigrateWeReadDirectory(legacy.string(), target.string()));
        for (const char* n : {"pos.wrp", "pos.wrq", "pos.wrp.bak", "pos.wrq.bak"}) {
            assert(fs::file_size(legacy / "acc2" / n) == 3 && fs::file_size(target / "acc2" / n) == 7);
        }
        fs::remove_all(base);
        std::puts("PASS  legacy WeRead directory migration (atomic rename + merge preserving target)");
    }
    Catalog batch(25);
    for (size_t i = 0; i < batch.size(); ++i) batch[i].uid = static_cast<int>(100 + i);
    const auto all = MissingChapters(batch, {100, 101, 104}, 0, 0);
    assert(all.size() == 22 && all.front() == 2 && all.back() == 24);
    const auto resume = MissingChapters(batch, {102, 103, 104}, 2, 20);
    assert(resume.size() == 17 && resume.front() == 5 && resume.back() == 21);
    assert(MissingChapters(batch, {123, 124}, 23, 20).empty());
    assert(MissingChapters(batch, {}, 25, 0).empty());
    assert(MissingChapters(batch, {123}, 23, 20) == std::vector<size_t>{24});
    std::vector<int> committed;
    auto plan = [&] { return MissingChapters(batch, committed, 0, 5); };
    auto paused = RunBatch(batch, plan(), stop, [&](const Chapter& ch, const BatchProgress& p) {
        assert(p.Done() == committed.size());
        committed.push_back(ch.uid);
        if (committed.size() == 2) stop = true;
        return WR_OK;
    });
    assert(paused.saved == 2 && plan().size() == 3);
    stop = false;
    auto partial = RunBatch(batch, plan(), stop, [&](const Chapter& ch, const BatchProgress&) {
        if (ch.uid == 102) return WR_ERR_HTTP;
        if (ch.uid == 103) return WR_ERR_NEED_PAY;
        committed.push_back(ch.uid);
        return WR_OK;
    });
    assert(partial.error == WR_OK && partial.saved == 1 && partial.failed == 1 && partial.skipped == 1);
    assert((plan() == std::vector<size_t>{2, 3}));
    auto no_space = RunBatch(batch, plan(), stop, [](const Chapter&, const BatchProgress&) { return WR_ERR_STORAGE; });
    assert(no_space.error == WR_ERR_STORAGE && no_space.saved == 0 && plan().size() == 2);
    auto retry = RunBatch(batch, plan(), stop, [&](const Chapter& ch, const BatchProgress&) {
        committed.insert(std::lower_bound(committed.begin(), committed.end(), ch.uid), ch.uid);
        return WR_OK;
    });
    assert(retry.saved == 2 && plan().empty());
    auto network = RunBatch(batch, all, stop, [](const Chapter&, const BatchProgress&) { return WR_ERR_HTTP; });
    assert(network.error == WR_ERR_HTTP && network.failed == 3);
    std::puts("PASS  WRP1/2, invalid summary, pause/resume, bounded windows and retry");

    {
        // Directory numbers must refer to the original catalog, even after a
        // resume that starts at chapter 3 and skips already cached chapters.
        const auto window = MissingChapters(batch, {102, 104}, 2, 7);
        assert((window == std::vector<size_t>{3, 5, 6, 7, 8}));
        std::vector<int> saved = {102, 104};
        const auto mixed = RunBatch(batch, window, stop, [&](const Chapter& ch, const BatchProgress& p) {
            if (ch.uid == 103 || ch.uid == 107) return WR_ERR_CRYPTO;
            assert(p.first_restricted == 4 && p.restricted > 0);
            if (ch.uid == 105) return WR_ERR_NEED_PAY;
            saved.push_back(ch.uid);
            return WR_OK;
        });
        assert(mixed.error == WR_OK && mixed.Done() == window.size() && mixed.saved == 2);
        assert(mixed.skipped == 3 && mixed.restricted == 2 && mixed.first_restricted == 4 && !mixed.failed);
        assert(mixed.Summary() == "新增 2 章，需购买 1 章");
        assert(mixed.RestrictionNote() == "离线受限 2 章，首个在目录第 4 章");
        const auto remaining = MissingChapters(batch, saved, 2, 7);
        assert((remaining == std::vector<size_t>{3, 5, 7}));
        const auto blocked = RunBatch(batch, remaining, stop,
                                      [](const Chapter&, const BatchProgress&) { return WR_ERR_CRYPTO; });
        assert(blocked.error == WR_OK && blocked.restricted == 3 && blocked.Done() == 3 && !blocked.saved);
        assert(blocked.Summary().find("在线阅读") != std::string::npos);
        assert(blocked.Summary().find("购买") == std::string::npos);

        const auto recovered = RunBatch(batch, window, stop, [](const Chapter&, const BatchProgress& p) {
            return p.Done() < 4 ? WR_ERR_CRYPTO : WR_OK;
        });
        assert(recovered.saved == 1 && recovered.restricted == 4 && recovered.Done() == 5);
        const auto interrupted = RunBatch(batch, window, stop, [](const Chapter&, const BatchProgress& p) {
            return p.Done() ? WR_ERR_STORAGE : WR_ERR_CRYPTO;
        });
        assert(interrupted.error == WR_ERR_STORAGE && interrupted.restricted == 1 && interrupted.Done() == 1);
        const auto cancelled = RunBatch(batch, window, stop, [&](const Chapter&, const BatchProgress&) {
            stop = true;
            return WR_ERR_CRYPTO;
        });
        assert(cancelled.Done() == 1 && cancelled.restricted == 1);
        stop = false;
        assert(retry.RestrictionNote().empty());
        std::puts("PASS  restricted chapters, paid chapters, all restricted, resumed catalog numbering and cancellation");
    }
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
