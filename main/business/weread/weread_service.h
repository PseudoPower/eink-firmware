#pragma once
#include <memory>
#include "weread_library.h"
#include "infra/image/raster_image.h"

namespace WeRead {
enum class Action { Open, Login, Logout, Refresh, Catalog, Covers };
struct Request {
    Action action = Action::Open;
    Book book;
    std::shared_ptr<const Shelf> shelf;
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
    std::string name;
    std::string account;
    std::string message;
    std::shared_ptr<const RasterImage> qr;
    std::shared_ptr<const Shelf> shelf;
    std::shared_ptr<const Catalog> catalog;
    std::vector<Picture> covers;
};

// UI thread only. Replacing or cancelling a request detaches old publications.
bool Start(Request request);
void Cancel();
std::shared_ptr<const Result> Take();
}  // namespace WeRead
