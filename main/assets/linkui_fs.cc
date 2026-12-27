#include "assets/linkui_fs.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <lvgl.h>

namespace {
extern const uint8_t icons[] asm("_binary_linkui_icons_bin_start");
extern const uint8_t end_icons[] asm("_binary_linkui_icons_bin_end");
struct Entry {
    const char* name;
    uint32_t offset;
    uint32_t length;
};
constexpr Entry entries[] = {
#include "linkui_icons.inc"
};

struct Cursor {
    const uint8_t* data;
    size_t size;
    uint32_t pos;
};

void* Open(lv_fs_drv_t*, const char* name, lv_fs_mode_t mode) {
    Cursor cursor{};
    if (mode != LV_FS_MODE_RD || !LinkuiLookup(name, &cursor.data, &cursor.size)) {
        return nullptr;
    }
    return new (std::nothrow) Cursor(cursor);
}

lv_fs_res_t Close(lv_fs_drv_t*, void* file) {
    delete static_cast<Cursor*>(file);
    return LV_FS_RES_OK;
}

lv_fs_res_t Read(lv_fs_drv_t*, void* file, void* buf, uint32_t count, uint32_t* actual) {
    auto& c = *static_cast<Cursor*>(file);
    *actual = std::min<size_t>(count, c.size - c.pos);
    memcpy(buf, c.data + c.pos, *actual);
    c.pos += *actual;
    return LV_FS_RES_OK;
}

lv_fs_res_t Seek(lv_fs_drv_t*, void* file, uint32_t pos, lv_fs_whence_t origin) {
    auto& c = *static_cast<Cursor*>(file);
    int64_t next = static_cast<int32_t>(pos);
    if (origin == LV_FS_SEEK_CUR) {
        next += c.pos;
    } else if (origin == LV_FS_SEEK_END) {
        next += static_cast<int64_t>(c.size);
    } else if (origin != LV_FS_SEEK_SET) {
        return LV_FS_RES_INV_PARAM;
    }
    if (next < 0 || next > static_cast<int64_t>(c.size)) {
        return LV_FS_RES_INV_PARAM;
    }
    c.pos = static_cast<uint32_t>(next);
    return LV_FS_RES_OK;
}

lv_fs_res_t Tell(lv_fs_drv_t*, void* file, uint32_t* pos) {
    *pos = static_cast<Cursor*>(file)->pos;
    return LV_FS_RES_OK;
}
}  // namespace

bool LinkuiLookup(const char* name, const uint8_t** data, size_t* size) {
    if (!name || !data || !size) {
        return false;
    }
    if (strncmp(name, "A:", 2) == 0) {
        name += 2;
    }
    if (*name == '/') {
        ++name;
    }
    const size_t bytes = end_icons - icons;
    for (const auto& e : entries) {
        if (strcmp(name, e.name) == 0 && e.offset <= bytes && e.length <= bytes - e.offset) {
            *data = icons + e.offset;
            *size = e.length;
            return true;
        }
    }
    return false;
}

void LinkuiRegisterIcons() {
    static lv_fs_drv_t driver;
    lv_fs_drv_init(&driver);
    driver.letter = 'A';
    driver.open_cb = Open;
    driver.close_cb = Close;
    driver.read_cb = Read;
    driver.seek_cb = Seek;
    driver.tell_cb = Tell;
    lv_fs_drv_register(&driver);
}
